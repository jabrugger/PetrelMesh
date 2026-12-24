#include "schema/capture.hpp"
#include "core/logger.hpp"
#include "fb/fb_metadata.hpp"
#include "schema/control_schema.hpp"
#include "schema/sql_name.hpp"

#include <algorithm>
#include <cstdio>
#include <set>

namespace petrelmesh {

namespace {

constexpr int kBlob = 261;

const TableMeta* find_table(const std::map<std::string, TableMeta>& schema, const std::string& name) {
    if (auto it = schema.find(name); it != schema.end()) return &it->second;
    const std::string up = upper_ascii(name);
    for (const auto& [n, meta] : schema) {
        if (upper_ascii(n) == up) return &meta;
    }
    return nullptr;
}

bool contains(const std::vector<std::string>& v, const std::string& name) {
    const std::string up = upper_ascii(name);
    return std::any_of(v.begin(), v.end(), [&](const std::string& x) { return upper_ascii(x) == up; });
}

std::string mapped(const TableRule& rule, const std::string& column) {
    for (const auto& [from, to] : rule.column_map) {
        if (upper_ascii(from) == upper_ascii(column) && !to.empty()) return to;
    }
    return column;
}

} // namespace

std::vector<CapturedTable> Capture::tables_of(const AppConfig& cfg, const std::string& node_id,
                                              const std::map<std::string, TableMeta>& schema, int max_key_bytes) {
    std::map<std::string, CapturedTable> out;
    std::set<std::string> whole; // tables that some link replicates with all their columns
    auto add = [&](const std::string& name, std::vector<std::string> key, const std::vector<std::string>& columns) {
        const TableMeta* meta = find_table(schema, name);
        CapturedTable& t = out[meta ? meta->name : name];
        t.name = meta ? meta->name : name;
        if (!meta) {
            t.problem = "it does not exist";
            return;
        }
        if (key.empty()) key = meta->pk_columns;
        if (t.key.empty()) t.key = key;
        else if (t.key != key) t.problem = "two links identify it with different columns";
        if (columns.empty() || (columns.size() == 1 && columns[0] == "*")) whole.insert(t.name);
        for (const auto& c : columns) {
            if (!contains(t.columns, c)) t.columns.push_back(c);
        }
        if (t.problem.empty()) t.problem = RowKey::problem(*meta, t.key, max_key_bytes);
    };

    for (const auto& link : cfg.links) {
        const bool sends = link.source == node_id, receives = link.target == node_id;
        if (!sends && !receives) continue;
        for (const auto& rule : link.tables) {
            if (contains(link.exclude_tables, rule.source_table)) continue;
            if (sends) {
                add(rule.source_table, rule.pk_columns, rule.columns);
                continue;
            }
            std::vector<std::string> key, columns;
            for (const auto& c : rule.pk_columns) key.push_back(mapped(rule, c));
            for (const auto& c : rule.columns) columns.push_back(mapped(rule, c));
            add(rule.target_table.empty() ? rule.source_table : rule.target_table, key, columns);
        }
        if (link.tables.empty()) {
            for (const auto& [name, meta] : schema) {
                if (!contains(link.exclude_tables, name)) add(name, {}, {});
            }
        }
    }

    std::vector<CapturedTable> list;
    for (auto& [name, t] : out) {
        if (whole.count(name)) t.columns.clear();
        list.push_back(std::move(t));
    }
    return list;
}

std::string Capture::key_format(const RowKey& key) {
    uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : key.sql("")) h = (h ^ c) * 1099511628211ULL;
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llX", static_cast<unsigned long long>(h));
    return buf;
}

std::string Capture::trigger_ddl(const TableMeta& table, const RowKey& key, int number, int engine_major,
                                 const std::vector<std::string>& columns, bool post_event) {
    const std::string t = std::to_string(number);
    // Firebird 3 has no time zones: its triggers write the local time and the sealer corrects it.
    // CAST(CURRENT_TIMESTAMP AT TIME ZONE 'UTC' AS TIMESTAMP) would give the local time too.
    const std::string now = engine_major >= 4
        ? "DATEDIFF(MILLISECOND FROM TIMESTAMP '1970-01-01 00:00:00 UTC' TO CURRENT_TIMESTAMP)"
        : "DATEDIFF(MILLISECOND FROM TIMESTAMP '1970-01-01 00:00:00' TO CURRENT_TIMESTAMP)";
    auto mark = [&](const std::string& k, const std::string& op) {
        return "    IF (RDB$GET_CONTEXT('USER_TRANSACTION', 'PM_APPLY') IS NULL OR NOT EXISTS (SELECT 1 FROM REPL_IN I"
               " WHERE I.T = " + t + " AND I.K = :" + k + " AND I.WIN = 1 AND I.OP IN ('" + op + "', 'X'))) THEN\n"
               "      INSERT INTO REPL_CAPTURE (ID, T, K, OP, TS, TX) VALUES (NEXT VALUE FOR REPL_CAPTURE_SEQ, " + t + ", :" + k +
               ", '" + op + "', " + now + ", CURRENT_TRANSACTION);\n";
    };

    // When only some columns replicate, an update that leaves them as they were is of no interest.
    std::string unchanged;
    for (const auto& name : columns) {
        const auto it = std::find_if(table.columns.begin(), table.columns.end(), [&](const ColumnMeta& c) {
            return upper_ascii(c.name) == upper_ascii(name);
        });
        if (it == table.columns.end() || it->computed) continue;
        if (it->field_type == kBlob) { // comparing BLOBs would cost more than sending the row
            unchanged.clear();
            break;
        }
        const std::string q = quote_name(it->name);
        unchanged += (unchanged.empty() ? "" : " AND ") + ("NEW." + q) + " IS NOT DISTINCT FROM OLD." + q;
    }

    std::string ddl = "CREATE OR ALTER TRIGGER " + trigger_name(number) + " FOR " + quote_name(table.name) +
        "\nACTIVE AFTER INSERT OR UPDATE OR DELETE POSITION 32000 AS\n"
        "DECLARE K TYPE OF COLUMN REPL_CAPTURE.K;\n"
        "DECLARE K0 TYPE OF COLUMN REPL_CAPTURE.K;\n"
        "BEGIN\n"
        "  /* PetrelMesh: writes down which row changed */\n"
        "  IF (RDB$GET_CONTEXT('USER_TRANSACTION', 'PM_LOAD') = '" + t + "') THEN EXIT;\n"
        "  IF (NOT DELETING) THEN K = " + key.sql("NEW.") + ";\n"
        "  IF (NOT INSERTING) THEN K0 = " + key.sql("OLD.") + ";\n";
    if (!unchanged.empty()) ddl += "  IF (UPDATING AND K = K0 AND " + unchanged + ") THEN EXIT;\n";
    ddl += "  IF (DELETING OR (UPDATING AND K <> K0)) THEN\n  BEGIN\n" + mark("K0", "D") + "  END\n"
           "  IF (NOT DELETING) THEN\n  BEGIN\n" + mark("K", "U") + "  END\n";
    if (post_event) ddl += std::string("  POST_EVENT '") + kCaptureEvent + "';\n";
    return ddl + "END";
}

Capture::Result Capture::install(FbConnection& conn, const std::map<std::string, TableMeta>& schema,
                                 const std::vector<CapturedTable>& tables, bool post_event) {
    Result res;
    std::map<std::string, std::string> existing; // source by name
    {
        auto tx = conn.start_transaction(true);
        for (auto& r : conn.prepare(*tx, "SELECT TRIM(RDB$TRIGGER_NAME), RDB$TRIGGER_SOURCE FROM RDB$TRIGGERS"
                                         " WHERE RDB$TRIGGER_NAME STARTING WITH 'REPL_CAP_' AND COALESCE(RDB$TRIGGER_INACTIVE, 0) = 0")->fetch_all_raw(conn, *tx)) {
            const auto& v = r[1];
            existing[r[0].str_val] = v.bytes_val.empty() ? v.str_val : std::string(v.bytes_val.begin(), v.bytes_val.end());
        }
        tx->commit();
    }
    std::set<std::string> keep;
    for (const auto& t : tables) {
        CapturedTable report = t;
        if (t.problem.empty()) {
            try {
                const TableMeta& meta = schema.at(t.name);
                const RowKey key(meta, t.key);
                const int number = ControlSchema::register_table(conn, meta.name, key_format(key));
                const std::string name = trigger_name(number);
                const std::string ddl = trigger_ddl(meta, key, number, conn.engine_major(), t.columns, post_event);
                const auto old = existing.find(name);
                // Firebird keeps the text from the AS on.
                if (old == existing.end() || old->second.empty() || !ddl.ends_with(old->second)) {
                    conn.execute_immediate(ddl);
                    ++res.changed;
                }
                // Whoever writes the table needs no permission of their own on the control tables.
                conn.execute_immediate("GRANT INSERT ON REPL_CAPTURE TO TRIGGER " + name);
                conn.execute_immediate("GRANT SELECT ON REPL_IN TO TRIGGER " + name);
                conn.execute_immediate("GRANT USAGE ON SEQUENCE REPL_CAPTURE_SEQ TO TRIGGER " + name);
                keep.insert(name);
                ++res.installed;
                continue;
            } catch (const std::exception& ex) {
                report.problem = ex.what();
            }
        }
        Logger::instance().warn("Capture", "Table " + t.name + " will not replicate: " + report.problem);
        res.problems.push_back(std::move(report));
    }

    auto tx = conn.start_transaction(true);
    const auto rows = conn.prepare(*tx, "SELECT RDB$TRIGGER_NAME FROM RDB$TRIGGERS WHERE RDB$TRIGGER_NAME STARTING WITH 'REPL_CAP_'")
                          ->fetch_all_raw(conn, *tx);
    tx->commit();
    for (const auto& r : rows) {
        std::string name = r[0].str_val;
        while (!name.empty() && name.back() == ' ') name.pop_back();
        if (keep.count(name)) continue;
        try {
            conn.execute_immediate("DROP TRIGGER " + name);
            Logger::instance().info("Capture", "Removed " + name + ": its table no longer replicates");
        } catch (const std::exception& ex) {
            Logger::instance().warn("Capture", "DROP TRIGGER " + name + ": " + ex.what());
        }
    }
    return res;
}

} // namespace petrelmesh
