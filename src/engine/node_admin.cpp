#include "engine/node_admin.hpp"
#include "core/logger.hpp"
#include "engine/node_state.hpp"
#include "engine/row_json.hpp"
#include "fb/fb_metadata.hpp"
#include "schema/control_schema.hpp"
#include "schema/row_key.hpp"
#include "schema/sql_name.hpp"
#include "core/messages.hpp"

#include <algorithm>
#include <stdexcept>

namespace petrelmesh {

namespace {

bool is_utf8(const std::string& s) {
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        const size_t more = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : 9;
        if (more == 9 || i + more >= s.size()) return false;
        for (size_t j = 1; j <= more; ++j) if ((static_cast<unsigned char>(s[i + j]) & 0xC0) != 0x80) return false;
        i += more + 1;
    }
    return true;
}

// Keys and rows are kept in the charset of their database. To show them, whatever is not UTF-8 is taken as Latin-1.
std::string readable(const std::string& s) {
    if (is_utf8(s)) return s;
    std::string out;
    for (const char ch : s) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c < 0x80) out += ch;
        else {
            out += static_cast<char>(0xC0 | (c >> 6));
            out += static_cast<char>(0x80 | (c & 0x3F));
        }
    }
    return out;
}

std::string readable_key(const std::string& key) {
    std::string out;
    for (const auto& p : RowKey::split(key)) out += (out.empty() ? "" : ", ") + p;
    return readable(out);
}

std::string to_hex(const std::string& s) {
    static const char* digits = "0123456789ABCDEF";
    std::string out;
    for (const char ch : s) {
        const unsigned char c = static_cast<unsigned char>(ch);
        out += digits[c >> 4];
        out += digits[c & 15];
    }
    return out;
}

std::string from_hex(const std::string& s) {
    auto digit = [](char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        throw std::runtime_error("Invalid key");
    };
    if (s.size() % 2) throw std::runtime_error("Invalid key");
    std::string out;
    for (size_t i = 0; i < s.size(); i += 2) out += static_cast<char>(digit(s[i]) * 16 + digit(s[i + 1]));
    return out;
}

} // namespace

NodeSetup prepare_node(const AppConfig& cfg, const NodeConfig& node) {
    NodeSetup out;
    const bool administrator = !node.sysdba_password.empty();
    {
        FbConnection conn;
        conn.connect(node, administrator);
        out.engine = conn.engine_version_str();
        ControlSchema::install(conn, node.id);
        if (administrator && !node.user.empty()) ControlSchema::ensure_replication_user(conn, node.user, node.password);
        const auto schema = FbMetadataReader::read_all_tables_meta(conn);
        auto r = Capture::install(conn, schema, Capture::tables_of(cfg, node.id, schema, ControlSchema::max_key_bytes(conn)),
                                  cfg.general.use_events);
        out.triggers = r.installed;
        out.changed_triggers = r.changed;
        if (r.changed > 0) {
            auto tx = conn.start_transaction(true);
            for (auto& a : conn.prepare(*tx, "SELECT TRIM(MON$USER), COALESCE(TRIM(MON$REMOTE_ADDRESS), ''), COALESCE(TRIM(MON$REMOTE_PROCESS), '')"
                                             " FROM MON$ATTACHMENTS WHERE MON$ATTACHMENT_ID <> CURRENT_CONNECTION AND MON$SYSTEM_FLAG = 0"
                                             " ORDER BY 3, 2")->fetch_all_raw(conn, *tx)) {
                std::string who = a[2].str_val.empty() ? "?" : a[2].str_val;
                if (!a[1].str_val.empty()) who += " (" + a[1].str_val + ")";
                out.open_connections.push_back(readable(who) + ", " + readable(a[0].str_val));
            }
            tx->commit();
        }
        out.problems = std::move(r.problems);
        AppConfig incoming = cfg;
        std::erase_if(incoming.links, [&](const LinkConfig& l) { return !l.enabled || l.target != node.id; });
        std::vector<std::string> received;
        for (const auto& t : Capture::tables_of(incoming, node.id, schema, ControlSchema::max_key_bytes(conn))) received.push_back(t.name);
        out.altering_triggers = SchemaAudit::row_altering_triggers(conn, node.user, received);
    }
    out.permissions = check_permissions(cfg, node);
    return out;
}

void request_sync(const AppConfig& cfg, const std::string& link_id, std::optional<InitialSync> mode) {
    const LinkConfig* link = cfg.find_link(link_id);
    if (!link) throw std::runtime_error(msg("Unknown link: {}", link_id));
    const NodeConfig* node = cfg.find_node(link->target);
    if (!node) throw std::runtime_error(msg("Unknown node: {}", link->target));
    DbSession target;
    target.conn().connect(*node);
    if (!ControlSchema::is_installed(target.conn())) {
        throw std::runtime_error(msg("Node {} is not prepared to replicate. Run: petrelmesh init-db --node {}",
                                     node->id, node->id));
    }
    const char state = !mode || *mode == InitialSync::Ask ? kNew : *mode == InitialSync::Replica ? kReplica : kMerge;
    target.begin_write(10);
    load_cursor(target, link_id);
    set_cursor_state(target, link_id, state, "");
    target.commit();
}

LinkStatus read_link_status(DbSession& source, DbSession& target, const LinkConfig& link) {
    LinkStatus s;
    s.id = link.id;
    s.description = link.description;
    s.source = link.source;
    s.target = link.target;
    s.source_engine = source.conn().engine_version_str();
    s.target_engine = target.conn().engine_version_str();
    target.begin_read();
    const auto cursor = target.query("SELECT L, SEAL, STATE, NOTE FROM REPL_CURSOR WHERE LINK = ?", {link.id});
    if (!cursor.empty()) {
        s.cursor = cursor[0][1].int_val;
        const char state = cursor[0][2].str_val.empty() ? static_cast<char>(kNew) : cursor[0][2].str_val[0];
        s.state = state == kActive ? LinkState::Running : state == kWaiting ? LinkState::NeedsDecision : LinkState::Syncing;
        s.note = cursor[0][3].str_val;
        const auto owed = target.query("SELECT COUNT(*), COUNT(ERROR_CODE) FROM REPL_OWED WHERE L = ?", {cursor[0][0].int_val});
        s.owed = owed[0][0].int_val;
        s.owed_with_error = owed[0][1].int_val;
    }
    s.open_conflicts = target.query("SELECT COUNT(*) FROM REPL_CONFLICT WHERE LINK = ? AND STATUS = 'O'", {link.id})[0][0].int_val;
    target.commit();
    source.begin_read();
    s.sealed = read_head(source).seal;
    if (s.cursor < s.sealed) s.pending = source.query("SELECT COUNT(*) FROM REPL_VERSION WHERE SEAL > ?", {s.cursor})[0][0].int_val;
    source.commit();
    return s;
}

std::vector<OwedRow> list_owed(DbSession& target, const std::string& node_id, int limit) {
    std::vector<OwedRow> out;
    target.begin_read();
    target.for_each("SELECT C.LINK, O.L, O.T, O.K, O.TABLE_NAME, O.ATTEMPTS, O.NEXT_MS, O.SINCE_MS, O.ERROR_CODE, O.ERROR_MSG"
                    " FROM REPL_OWED O JOIN REPL_CURSOR C ON C.L = O.L ORDER BY O.SINCE_MS ROWS " + std::to_string(limit), {}, [&](Row& r) {
        OwedRow o;
        o.node = node_id;
        o.link = r[0].str_val;
        o.link_number = static_cast<int>(r[1].int_val);
        o.table_number = static_cast<int>(r[2].int_val);
        o.key = readable_key(r[3].str_val);
        o.key_hex = to_hex(r[3].str_val);
        o.table = r[4].str_val;
        o.attempts = static_cast<int>(r[5].int_val);
        o.next_ms = r[6].int_val;
        o.since_ms = r[7].int_val;
        o.error_code = static_cast<int>(r[8].int_val);
        o.error = readable(r[9].str_val);
        out.push_back(std::move(o));
        return true;
    });
    target.commit();
    return out;
}

int64_t retry_owed(DbSession& target, const std::string& link_id, int table_number, const std::string& key_hex) {
    std::string where = "NEXT_MS > 0";
    Params params;
    if (!link_id.empty()) {
        where += " AND L = (SELECT L FROM REPL_CURSOR WHERE LINK = ?)";
        params.emplace_back(link_id);
    }
    if (!key_hex.empty()) {
        where += " AND T = ? AND K = ?";
        params.emplace_back(table_number);
        params.emplace_back(from_hex(key_hex));
    }
    target.begin_write(10);
    const int64_t n = target.query("SELECT COUNT(*) FROM REPL_OWED WHERE " + where, params)[0][0].int_val;
    target.execute("UPDATE REPL_OWED SET NEXT_MS = 0 WHERE " + where, params);
    target.commit();
    return n;
}

int64_t read_identity(DbSession& node) {
    node.begin_read();
    const int64_t id = read_head(node).node;
    node.commit();
    return id;
}

std::vector<ConflictRow> list_conflicts(DbSession& node, const std::string& node_id, bool only_open, int limit,
                                        const std::map<int64_t, std::string>& names) {
    std::vector<ConflictRow> out;
    node.begin_read();
    node.for_each(std::string("SELECT ID, LINK, TABLE_NAME, K, WIN_VER, WIN_NODE, LOST_VER, LOST_ROW, LOST_CHARSET, STATUS, AT_MS FROM REPL_CONFLICT") +
                  (only_open ? " WHERE STATUS = 'O'" : "") + " ORDER BY ID DESC ROWS " + std::to_string(limit), {}, [&](Row& r) {
        ConflictRow c;
        c.node = c.loser = node_id; // a node keeps the conflicts that its own edits lost
        c.id = r[0].int_val;
        c.link = r[1].str_val;
        c.table = r[2].str_val;
        c.key = readable_key(r[3].str_val);
        c.won_ms = version_time_ms(r[4].int_val);
        c.lost_ms = version_time_ms(r[6].int_val);
        if (const auto n = names.find(r[5].int_val); n != names.end()) c.winner = n->second;
        c.lost_row = readable(std::string(r[7].bytes_val.begin(), r[7].bytes_val.end()));
        c.charset = r[8].str_val;
        c.status = r[9].str_val.empty() ? 'N' : r[9].str_val[0];
        c.at_ms = r[10].int_val;
        out.push_back(std::move(c));
        return true;
    });
    node.commit();
    return out;
}

bool resolve_conflict(DbSession& node, int64_t id) {
    node.begin_write(10);
    const bool found = !node.query("SELECT 1 FROM REPL_CONFLICT WHERE ID = ?", {id}).empty();
    node.execute("UPDATE REPL_CONFLICT SET STATUS = 'R' WHERE ID = ?", {id});
    node.commit();
    return found;
}

void restore_conflict(const AppConfig& cfg, const NodeConfig& node, int64_t id) {
    std::string table, key, json, charset;
    {
        DbSession db;
        db.conn().connect(node);
        db.begin_read();
        const auto rows = db.query("SELECT TABLE_NAME, K, LOST_ROW, LOST_CHARSET FROM REPL_CONFLICT WHERE ID = ?", {id});
        if (rows.empty()) throw std::runtime_error(msg("Conflict {} does not exist in node {}", id, node.id));
        table = rows[0][0].str_val;
        key = rows[0][1].str_val;
        json.assign(rows[0][2].bytes_val.begin(), rows[0][2].bytes_val.end());
        charset = rows[0][3].str_val;
        db.commit();
    }
    // The text was kept as the link read it, which may be a charset other than the one the node is configured with.
    NodeConfig as_kept = node;
    if (!charset.empty()) as_kept.charset = charset;
    DbSession db;
    db.conn().connect(as_kept);
    const auto schema = FbMetadataReader::read_all_tables_meta(db.conn());
    const auto tables = Capture::tables_of(cfg, node.id, schema, ControlSchema::max_key_bytes(db.conn()));
    const auto t = std::find_if(tables.begin(), tables.end(), [&](const CapturedTable& c) { return c.name == table; });
    if (t == tables.end() || !t->problem.empty()) throw std::runtime_error(msg("Table {} no longer replicates in node {}", table, node.id));
    const TableMeta& meta = schema.at(table);
    const RowKey identity(meta, t->key);

    db.begin_write(10);
    if (json.empty()) {
        Params parts;
        for (auto& p : identity.exact_params(key)) parts.emplace_back(std::move(p));
        db.execute("DELETE FROM " + quote_name(table) + " WHERE " + identity.exact_sql(), parts);
    } else {
        std::string columns, values, matching;
        Row row;
        bool always = false;
        for (auto& [name, value] : row_from_json(json)) {
            const ColumnMeta* c = meta.find_column(name);
            if (!c || c->computed) continue; // the table has changed since then
            columns += (columns.empty() ? "" : ", ") + quote_name(name);
            values += values.empty() ? "?" : ", ?";
            always = always || c->identity_always;
            row.push_back(std::move(value));
        }
        for (size_t i = 0; i < identity.size(); ++i) matching += (i ? ", " : "") + quote_name(identity.column(i));
        const auto failed = db.write_rows("UPDATE OR INSERT INTO " + quote_name(table) + " (" + columns + ")" +
                                          (always ? " OVERRIDING SYSTEM VALUE" : "") + " VALUES (" + values + ") MATCHING (" + matching + ")", {&row});
        if (!failed.empty()) throw failed[0].error;
    }
    db.execute("UPDATE REPL_CONFLICT SET STATUS = 'R' WHERE ID = ?", {id});
    db.commit();
    Logger::instance().info("Conflict", node.id + ": the edit of " + table + " that lost conflict " + std::to_string(id) + " was written again");
}

} // namespace petrelmesh
