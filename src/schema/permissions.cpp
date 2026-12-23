#include "schema/permissions.hpp"
#include "core/config.hpp"
#include "core/logger.hpp"
#include "fb/fb_connection.hpp"
#include "schema/sql_name.hpp"

#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <utility>

namespace petrelmesh {

namespace {

std::string to_upper(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

struct Needs {
    bool read = false;
    bool write = false;
};

struct Table {
    std::string name;
    std::vector<std::string> columns; // without the computed ones
    bool has_key = false;
};

std::vector<Table> read_tables(FbConnection& conn) {
    auto tx = conn.start_transaction(true);
    auto stmt = conn.prepare(*tx,
        "SELECT TRIM(R.RDB$RELATION_NAME), TRIM(RF.RDB$FIELD_NAME), "
        "  (SELECT COUNT(*) FROM RDB$RELATION_CONSTRAINTS C "
        "    WHERE C.RDB$RELATION_NAME = R.RDB$RELATION_NAME AND C.RDB$CONSTRAINT_TYPE = 'PRIMARY KEY') "
        "FROM RDB$RELATIONS R "
        "JOIN RDB$RELATION_FIELDS RF ON RF.RDB$RELATION_NAME = R.RDB$RELATION_NAME "
        "JOIN RDB$FIELDS F ON F.RDB$FIELD_NAME = RF.RDB$FIELD_SOURCE "
        "WHERE COALESCE(R.RDB$SYSTEM_FLAG, 0) = 0 AND R.RDB$VIEW_BLR IS NULL AND F.RDB$COMPUTED_BLR IS NULL "
        "  AND R.RDB$RELATION_NAME NOT STARTING WITH 'REPL_' AND R.RDB$RELATION_NAME NOT STARTING WITH 'RDB$RPL_' "
        "ORDER BY R.RDB$RELATION_NAME, RF.RDB$FIELD_POSITION");
    std::vector<Table> out;
    stmt->for_each_row(conn, *tx, nullptr, [&](std::vector<ColumnValue>& r) {
        if (out.empty() || out.back().name != r[0].str_val) out.push_back({r[0].str_val, {}, r[2].int_val > 0});
        out.back().columns.push_back(r[1].str_val);
    });
    tx->commit();
    return out;
}

// By upper-case table name.
std::map<std::string, Needs> tables_of_links(const AppConfig& cfg, const std::string& node_id, const std::vector<Table>& tables) {
    std::map<std::string, Needs> out;
    const std::string id = to_upper(node_id);
    for (const auto& link : cfg.links) {
        const bool sends = to_upper(link.source) == id, receives = to_upper(link.target) == id;
        if (!link.enabled || (!sends && !receives)) continue;
        const LinkConfig* back = find_reverse_link(cfg, link);
        std::set<std::string> excluded;
        for (const auto& t : link.exclude_tables) excluded.insert(to_upper(t));
        auto add = [&](const std::string& source_table, const std::string& target_table) {
            if (excluded.count(to_upper(source_table))) return;
            if (back && policy_of(*back, target_table) == ConflictPolicy::OneWay) return; // the source only receives it
            if (sends) out[to_upper(source_table)].read = true;
            if (receives) out[to_upper(target_table)].write = true;
        };
        if (link.tables.empty()) {
            for (const auto& t : tables) {
                if (t.has_key) add(t.name, t.name);
            }
        }
        for (const auto& r : link.tables) add(r.source_table, r.target_table.empty() ? r.source_table : r.target_table);
    }
    return out;
}

std::string grant_target(const std::string& type, std::string object) {
    if (type == "COLUMN") object.resize(object.rfind('.')); // TABLE.COLUMN: ask for the whole table
    const std::string name = quote_name(object);
    if (type == "TABLE" || type == "VIEW" || type == "COLUMN") return name;
    return (type == "GENERATOR" ? "SEQUENCE" : type) + " " + name;
}

void check(const AppConfig& cfg, const NodeConfig& node, PermissionReport& rep) {
    FbConnection conn;
    conn.connect(node);
    const auto tables = read_tables(conn);
    const auto needs = tables_of_links(cfg, node.id, tables);

    auto tx = conn.start_transaction(true); // read-only: nothing is run here, and this makes sure of it
    rep.user = conn.prepare(*tx, "SELECT TRIM(CURRENT_USER) FROM RDB$DATABASE")->fetch_all_raw(conn, *tx).at(0).at(0).str_val;

    std::vector<std::pair<std::string, std::vector<std::string>>> missing; // object, privileges
    for (const auto& t : tables) {
        const auto it = needs.find(to_upper(t.name));
        if (it == needs.end()) continue;
        const std::string name = quote_name(t.name);
        std::vector<std::string> sql = {"SELECT " + quote_name(t.columns.front()) + " FROM " + name + " WHERE 1 = 0"};
        if (it->second.write) {
            std::string set;
            for (const auto& c : t.columns) set += (set.empty() ? "" : ", ") + quote_name(c) + " = NULL";
            sql.push_back("INSERT INTO " + name + " DEFAULT VALUES");
            sql.push_back("UPDATE " + name + " SET " + set + " WHERE 1 = 0");
            sql.push_back("DELETE FROM " + name + " WHERE 1 = 0");
        }
        bool fails = false;
        for (const auto& s : sql) {
            try {
                conn.prepare(*tx, s);
            } catch (const FbError& ex) {
                if (ex.is_network_error()) throw;
                if (!ex.has_code(isc_no_priv) || ex.strings().size() < 3) {
                    Logger::instance().debug("Permissions", t.name + ": " + ex.what());
                    continue;
                }
                fails = true;
                const std::string object = grant_target(ex.strings()[1], ex.strings()[2]);
                auto m = std::find_if(missing.begin(), missing.end(), [&](const auto& p) { return p.first == object; });
                if (m == missing.end()) m = missing.insert(missing.end(), {object, {}});
                if (std::find(m->second.begin(), m->second.end(), ex.strings()[0]) == m->second.end()) m->second.push_back(ex.strings()[0]);
            }
        }
        if (fails) rep.tables.push_back(t.name);
    }
    tx->commit();

    for (const auto& [object, privileges] : missing) {
        std::string list;
        for (const auto& p : privileges) list += (list.empty() ? "" : ", ") + p;
        rep.grants.push_back("GRANT " + list + " ON " + object + " TO USER " + quote_name(rep.user));
    }
}

} // namespace

PermissionReport check_permissions(const AppConfig& cfg, const NodeConfig& node) {
    PermissionReport rep;
    rep.user = node.user;
    const std::string id = to_upper(node.id);
    const bool linked = std::any_of(cfg.links.begin(), cfg.links.end(), [&](const auto& l) {
        return to_upper(l.source) == id || to_upper(l.target) == id;
    });
    if (!linked || to_upper(node.user) == "SYSDBA") return rep; // SYSDBA can do everything
    try {
        check(cfg, node, rep);
    } catch (const std::exception& ex) {
        rep.error = ex.what();
    }
    return rep;
}

} // namespace petrelmesh
