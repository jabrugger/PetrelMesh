#include "schema/control_schema.hpp"
#include "core/config.hpp"
#include "core/logger.hpp"
#include "fb/fb_metadata.hpp"
#include "schema/row_key.hpp"
#include "schema/sql_name.hpp"

#include <algorithm>
#include <chrono>
#include <random>
#include <stdexcept>

namespace petrelmesh {

namespace {

const char* const kTableNames[] = {
    "REPL_NODE", "REPL_TABLE", "REPL_CAPTURE", "REPL_VERSION", "REPL_SEAL", "REPL_CURSOR", "REPL_SCOPE", "REPL_OWED", "REPL_ACK",
    "REPL_CONFLICT", "REPL_CLAIM", "REPL_IN"
};
constexpr int kSchemaVersion = 1; // of the control tables
const char* const kSequenceNames[] = {"REPL_CAPTURE_SEQ", "REPL_CONFLICT_SEQ"};

std::vector<std::vector<ColumnValue>> query(FbConnection& conn, const std::string& sql) {
    auto tx = conn.start_transaction(true);
    auto rows = conn.prepare(*tx, sql)->fetch_all_raw(conn, *tx);
    tx->commit();
    return rows;
}

// LINK is the id of the link in the configuration. *_MS are UTC milliseconds since 1970.
std::string table_ddl(const std::string& name, const std::string& k) {
    if (name == "REPL_NODE") { // one row: this node
        return "(ID SMALLINT NOT NULL PRIMARY KEY, NODE BIGINT NOT NULL, NAME VARCHAR(63) CHARACTER SET UTF8 NOT NULL,"
               " SEAL BIGINT NOT NULL, FLOOR_VER BIGINT NOT NULL, SCHEMA_VERSION SMALLINT NOT NULL)";
    }
    if (name == "REPL_TABLE") {
        return "(T SMALLINT NOT NULL PRIMARY KEY, NAME VARCHAR(63) CHARACTER SET UTF8 NOT NULL UNIQUE,"
               " KEY_FORMAT VARCHAR(16) CHARACTER SET ASCII NOT NULL)";
    }
    if (name == "REPL_CAPTURE") { // the only one that the application writes, and it only inserts
        return "(ID BIGINT NOT NULL PRIMARY KEY, T SMALLINT NOT NULL, K " + k + " NOT NULL,"
               " OP CHAR(1) CHARACTER SET ASCII NOT NULL, TS BIGINT NOT NULL, TX BIGINT NOT NULL)";
    }
    if (name == "REPL_VERSION") { // SEAL is null while a received change has not been numbered here
        return "(T SMALLINT NOT NULL, K " + k + " NOT NULL, VER BIGINT NOT NULL, NODE BIGINT NOT NULL, SEAL BIGINT,"
               " BASE_VER BIGINT NOT NULL, BASE_NODE BIGINT NOT NULL, PRIMARY KEY (T, K))";
    }
    if (name == "REPL_SEAL") {
        return "(SEAL BIGINT NOT NULL PRIMARY KEY, STAMP BIGINT NOT NULL, AT_MS BIGINT NOT NULL)";
    }
    if (name == "REPL_CURSOR") { // STATE: see LinkState in node_state.hpp. SYNC_NO counts the reconciliations
        return "(L SMALLINT NOT NULL PRIMARY KEY, LINK VARCHAR(64) CHARACTER SET UTF8 NOT NULL UNIQUE,"
               " SEAL BIGINT NOT NULL, SEEN BIGINT NOT NULL, STAMP BIGINT NOT NULL, SYNC_NO INTEGER NOT NULL,"
               " STATE CHAR(1) CHARACTER SET ASCII NOT NULL,"
               " NOTE VARCHAR(2000) CHARACTER SET NONE, AT_MS BIGINT NOT NULL)";
    }
    if (name == "REPL_SCOPE") { // tables (as numbered in the source) and columns, summarized, that the link was reconciled with
        return "(L SMALLINT NOT NULL, T SMALLINT NOT NULL, SCOPE BIGINT NOT NULL, PRIMARY KEY (L, T))";
    }
    if (name == "REPL_OWED") { // T and K as in the source; OWN_T and OWN_K as here
        return "(L SMALLINT NOT NULL, T SMALLINT NOT NULL, K " + k + " NOT NULL,"
               " TABLE_NAME VARCHAR(63) CHARACTER SET UTF8 NOT NULL, OWN_T SMALLINT NOT NULL, OWN_K " + k + ","
               " ATTEMPTS INTEGER NOT NULL, NEXT_MS BIGINT NOT NULL, SINCE_MS BIGINT NOT NULL, ERROR_CODE INTEGER,"
               " ERROR_MSG VARCHAR(1000) CHARACTER SET NONE, PRIMARY KEY (L, T, K))";
    }
    // SEAL is -1 when this node stopped waiting for the target. AGAIN is 1 when a table that was copied whole into this
    // node may have rows without a version, which the target cannot know about: both have to be reconciled again.
    if (name == "REPL_ACK") {
        return "(LINK VARCHAR(64) CHARACTER SET UTF8 NOT NULL PRIMARY KEY, SEAL BIGINT NOT NULL, SEEN BIGINT NOT NULL,"
               " SYNC_NO INTEGER NOT NULL, AGAIN SMALLINT NOT NULL, AT_MS BIGINT NOT NULL)";
    }
    if (name == "REPL_CONFLICT") { // STATUS: N noted, O open (somebody has to look at it), R resolved
        return "(ID BIGINT NOT NULL PRIMARY KEY, LINK VARCHAR(64) CHARACTER SET UTF8 NOT NULL,"
               " TABLE_NAME VARCHAR(63) CHARACTER SET UTF8 NOT NULL, K " + k + " NOT NULL,"
               " WIN_VER BIGINT NOT NULL, WIN_NODE BIGINT NOT NULL, LOST_VER BIGINT NOT NULL, LOST_NODE BIGINT NOT NULL,"
               " LOST_ROW BLOB SUB_TYPE 0, LOST_CHARSET VARCHAR(31) CHARACTER SET ASCII,"
               " STATUS CHAR(1) CHARACTER SET ASCII NOT NULL, AT_MS BIGINT NOT NULL)";
    }
    if (name == "REPL_CLAIM") { // the process that attends the links between two nodes; see PairClaim
        return "(NODE_A VARCHAR(63) CHARACTER SET UTF8 NOT NULL, NODE_B VARCHAR(63) CHARACTER SET UTF8 NOT NULL,"
               " OWNER BIGINT NOT NULL, BEAT BIGINT NOT NULL, WHO VARCHAR(300) CHARACTER SET ASCII NOT NULL,"
               " AT_MS BIGINT NOT NULL, PRIMARY KEY (NODE_A, NODE_B))";
    }
    // REPL_IN, the batch being applied by the current transaction
    return "(N INTEGER NOT NULL, T SMALLINT NOT NULL, K " + k + " NOT NULL, OP CHAR(1) CHARACTER SET ASCII NOT NULL,"
           " VER BIGINT NOT NULL, NODE BIGINT NOT NULL, BASE_VER BIGINT NOT NULL, BASE_NODE BIGINT NOT NULL,"
           " FORCED SMALLINT NOT NULL, WIN SMALLINT, LOST_VER BIGINT, LOST_NODE BIGINT, PRIMARY KEY (T, K)) ON COMMIT DELETE ROWS";
}

} // namespace

int64_t utc_now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

int64_t ControlSchema::new_identity() {
    static thread_local std::mt19937_64 rng{std::random_device{}()};
    return (utc_now_ms() << 20) | static_cast<int64_t>(rng() & 0xFFFFF);
}

int ControlSchema::max_key_bytes(FbConnection& conn) {
    const auto rows = query(conn, "SELECT MON$PAGE_SIZE FROM MON$DATABASE");
    return RowKey::max_bytes_for_page(rows.empty() ? 4096 : static_cast<int>(rows[0][0].int_val));
}

bool ControlSchema::is_installed(FbConnection& conn) {
    if (!FbMetadataReader::table_exists(conn, "REPL_NODE") || !FbMetadataReader::table_exists(conn, "REPL_IN") ||
        !FbMetadataReader::table_exists(conn, "REPL_CLAIM")) return false;
    const auto node = query(conn, "SELECT SCHEMA_VERSION FROM REPL_NODE WHERE ID = 1");
    if (!node.empty() && node[0][0].int_val > kSchemaVersion) {
        throw std::runtime_error("La base fue preparada por una version mas nueva de PetrelMesh; actualice este programa");
    }
    return !node.empty();
}

void ControlSchema::install(FbConnection& conn, const std::string& node_name) {
    const std::string k = "VARCHAR(" + std::to_string(max_key_bytes(conn)) + ") CHARACTER SET OCTETS";
    for (const std::string name : kSequenceNames) {
        if (!FbMetadataReader::generator_exists(conn, name)) conn.execute_immediate("CREATE SEQUENCE " + name);
    }
    for (const std::string name : kTableNames) {
        if (FbMetadataReader::table_exists(conn, name)) continue;
        conn.execute_immediate((name == "REPL_IN" ? "CREATE GLOBAL TEMPORARY TABLE " : "CREATE TABLE ") + name + " " + table_ddl(name, k));
        // RowKey::problem() rejects the tables whose keys would not fit, so these indexes never fail for the application.
        if (name == "REPL_CAPTURE") conn.execute_immediate("CREATE INDEX REPL_CAPTURE_K ON REPL_CAPTURE (T, K)");
        if (name == "REPL_VERSION") conn.execute_immediate("CREATE INDEX REPL_VERSION_SEAL ON REPL_VERSION (SEAL)");
        if (name == "REPL_OWED") conn.execute_immediate("CREATE INDEX REPL_OWED_NEXT ON REPL_OWED (L, NEXT_MS)");
        Logger::instance().info("Schema", "Created " + name);
    }
    if (query(conn, "SELECT NODE FROM REPL_NODE WHERE ID = 1").empty()) {
        conn.execute_immediate("INSERT INTO REPL_NODE (ID, NODE, NAME, SEAL, FLOOR_VER, SCHEMA_VERSION) VALUES (1, " +
                               std::to_string(new_identity()) + ", " + quote_literal(node_name) + ", 0, 0, " + std::to_string(kSchemaVersion) + ")");
    }
}

std::map<std::string, ControlSchema::TableEntry> ControlSchema::tables(FbConnection& conn) {
    std::map<std::string, TableEntry> out;
    for (const auto& r : query(conn, "SELECT T, NAME, KEY_FORMAT FROM REPL_TABLE")) {
        out[r[1].str_val] = {static_cast<int>(r[0].int_val), r[2].str_val};
    }
    return out;
}

int ControlSchema::register_table(FbConnection& conn, const std::string& table, const std::string& key_format) {
    const auto known = tables(conn);
    int number = 0;
    if (auto it = known.find(table); it != known.end()) {
        number = it->second.number;
        if (it->second.key_format == key_format) return number;
    } else {
        for (const auto& [name, entry] : known) number = std::max(number, entry.number);
        ++number;
    }
    if (number > 32000) throw std::runtime_error("Demasiadas tablas para replicar");
    conn.execute_immediate("UPDATE OR INSERT INTO REPL_TABLE (T, NAME, KEY_FORMAT) VALUES (" + std::to_string(number) + ", " +
                           quote_literal(table) + ", " + quote_literal(key_format) + ") MATCHING (T)");
    return number;
}

void ControlSchema::ensure_replication_user(FbConnection& conn, const std::string& user, const std::string& password) {
    const std::string name = upper_ascii(user);
    const std::string secret = resolve_secret_value(password);
    if (name.empty() || name == "SYSDBA") return;
    auto attempt = [&](const std::string& what, const std::string& sql) {
        try {
            conn.execute_immediate(sql);
        } catch (const std::exception& ex) {
            Logger::instance().warn("Schema", what + ": " + ex.what());
        }
    };
    bool exists = false;
    try {
        exists = !query(conn, "SELECT 1 FROM SEC$USERS WHERE SEC$USER_NAME = " + quote_literal(name)).empty();
    } catch (const std::exception&) {
        // SEC$USERS is not readable with some security databases; CREATE USER will tell
    }
    if (!exists && !secret.empty()) {
        attempt("CREATE USER " + name, "CREATE USER " + quote_name(name) + " PASSWORD " + quote_literal(secret));
    }
    for (const std::string table : kTableNames) attempt("GRANT " + table, "GRANT ALL ON " + table + " TO USER " + quote_name(name));
    for (const std::string seq : kSequenceNames) {
        attempt("GRANT " + seq, "GRANT USAGE ON SEQUENCE " + seq + " TO USER " + quote_name(name));
    }
}

} // namespace petrelmesh
