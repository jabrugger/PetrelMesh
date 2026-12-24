#pragma once

#include "core/messages.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace petrelmesh {

class ConfigError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Which edit stays when two nodes change the same row without knowing about each other.
enum class ConflictPolicy {
    Newest, // the most recent one
    OneWay, // always the source's: the target does not edit the table, and if it does, its edit is undone
    Manual  // the most recent one, and somebody has to look at the conflict
};

inline std::string to_string(ConflictPolicy p) {
    switch (p) {
        case ConflictPolicy::Newest: return "newest";
        case ConflictPolicy::OneWay: return "one_way";
        case ConflictPolicy::Manual: return "manual";
    }
    return "newest";
}

inline ConflictPolicy parse_conflict_policy(const std::string& s) {
    if (s == "newest")  return ConflictPolicy::Newest;
    if (s == "one_way") return ConflictPolicy::OneWay;
    if (s == "manual")  return ConflictPolicy::Manual;
    throw ConfigError(msg("Invalid conflict policy '{}' (expected: newest, one_way, manual)", s));
}

// What to do with rows that differ when a link starts, if no version says which one is right.
enum class InitialSync {
    Ask,     // stop and wait for the operator
    Replica, // the target becomes a copy of the source
    Merge    // rows that only the target has are kept and sent back
};

inline std::string to_string(InitialSync p) {
    switch (p) {
        case InitialSync::Ask:     return "ask";
        case InitialSync::Replica: return "replica";
        case InitialSync::Merge:   return "merge";
    }
    return "ask";
}

inline InitialSync parse_initial_sync(const std::string& s) {
    if (s == "ask")     return InitialSync::Ask;
    if (s == "replica") return InitialSync::Replica;
    if (s == "merge")   return InitialSync::Merge;
    throw ConfigError(msg("Invalid initial_sync '{}' (expected: ask, replica, merge)", s));
}

struct NodeConfig {
    std::string id;
    std::string database;
    std::string user = "REPLIC";
    std::string password;
    std::string sysdba_user = "SYSDBA";
    std::string sysdba_password;
    std::string charset = "ISO8859_1";
    std::string wire_crypt = "Enabled"; // Legacy | Enabled | Required
    std::string auth_client = "Srp256,Srp,Legacy_Auth,Win_Sspi";
    std::string fbclient_path;
};

struct TableRule {
    std::string source_table;
    std::string target_table; // empty => same as source_table
    std::vector<std::string> pk_columns; // optional override; empty => auto-discover
    std::vector<std::string> columns;    // empty or ["*"] => all non-computed columns
    std::map<std::string, std::string> column_map; // src_col -> dst_col
    std::optional<ConflictPolicy> conflict; // overrides the policy of the link
};

struct LinkConfig {
    std::string id;
    std::string description;
    std::string source; // node id
    std::string target; // node id
    bool enabled = true;
    int poll_interval_ms = 2000;
    int batch_size = 500;
    ConflictPolicy conflict = ConflictPolicy::Newest;
    InitialSync initial_sync = InitialSync::Ask;
    int fk_max_depth = 5;       // parents fetched on demand: how many levels
    bool use_batch_api = true;  // Firebird 4+; Firebird 3 always works row by row
    std::vector<TableRule> tables;
    std::vector<std::string> exclude_tables;
};

struct GeneralConfig {
    std::string instance_name = "petrelmesh";
    int gc_interval_sec = 300;
    int retention_days = 30;
    int max_offline_days = 30;  // a target silent for longer stops holding back the purge and has to be reconciled
    int clock_warn_sec = 2;     // difference with UTC that raises a warning
    int clock_max_sec = 300;    // difference that stops the node from sending changes
    bool use_events = true;
    std::string fbclient_path;
};

struct WebConfig {
    bool enabled = true;
    std::string host = "127.0.0.1";
    int port = 8090;
    std::string auth_token;
    std::string public_url; // address that the browser uses when there is a proxy in front, e.g. https://panel.example.com
    std::string language = "auto";
};

struct LoggingConfig {
    std::string level = "INFO";
    std::string dir = "logs";
    int max_file_mb = 20;
    int max_files = 10;
};

struct AppConfig {
    GeneralConfig general;
    WebConfig web;
    LoggingConfig logging;
    std::vector<NodeConfig> nodes;
    std::vector<LinkConfig> links;

    const NodeConfig* find_node(const std::string& id) const {
        for (const auto& n : nodes) {
            if (n.id == id) return &n;
        }
        return nullptr;
    }

    const LinkConfig* find_link(const std::string& id) const {
        for (const auto& l : links) {
            if (l.id == id) return &l;
        }
        return nullptr;
    }
};

struct ColumnValue {
    enum class Kind {
        Null,
        Int64,
        Int128,
        Double,
        Boolean,
        Text,
        Date,
        Time,
        Timestamp,
        TimeTz,
        TimestampTz,
        Dec16,
        Dec34,
        Blob
    };

    Kind kind = Kind::Null;
    int sql_type = 0;
    int sub_type = 0;
    int scale = 0;

    int64_t int_val = 0;
    double double_val = 0.0;
    bool bool_val = false;
    std::string str_val;
    std::vector<uint8_t> bytes_val; // BLOB payload

    // Raw 16-byte storage for SQL_INT128 / SQL_DEC16 / SQL_DEC34 / TZ structs
    std::array<uint8_t, 16> raw16{};
    uint16_t tz_id = 0;

    // Decoded date/time fields
    unsigned year = 0, month = 0, day = 0;
    unsigned hour = 0, minute = 0, second = 0, fractions = 0; // fractions in 100-ns units (ISC_TIME_SECONDS_PRECISION = 10000)

    bool is_null() const noexcept { return kind == Kind::Null; }
};

struct ColumnMeta {
    std::string name;
    int field_type = 0;  // RDB$FIELD_TYPE
    int sub_type = 0;    // RDB$FIELD_SUB_TYPE
    int length = 0;      // RDB$FIELD_LENGTH
    int scale = 0;       // RDB$FIELD_SCALE
    int charset_id = 0;
    int char_length = 0;     // characters, for CHAR and VARCHAR
    std::string charset;     // charset name, for CHAR and VARCHAR
    int collation_flags = 0; // RDB$COLLATION_ATTRIBUTES: 2 ignores case, 4 ignores accents
    // For columns of a unique index that ignores accents: the bytes of each accented capital and of the plain one it equals.
    std::vector<std::pair<std::string, std::string>> accents;
    bool nullable = true;
    bool computed = false;
    bool identity_always = false; // GENERATED ALWAYS AS IDENTITY: a value has to be forced in
    bool is_pk = false;
};

struct ForeignKeyMeta {
    std::string constraint_name;
    std::string table_name;
    std::string ref_table_name;
    std::vector<std::string> columns;
    std::vector<std::string> ref_columns;
    std::string delete_rule; // RESTRICT, NO ACTION, CASCADE, SET NULL, SET DEFAULT
};

struct TriggerInfo {
    std::string name;
    std::string table_name;
    int type = 0;
    int sequence = 0;
    bool inactive = false;
    std::string source;
};

struct TableMeta {
    std::string name;
    std::vector<ColumnMeta> columns;
    std::vector<std::string> pk_columns;
    std::vector<ForeignKeyMeta> foreign_keys;
    std::vector<std::vector<std::string>> unique_keys; // columns of each active unique index, primary key included

    const ColumnMeta* find_column(const std::string& col_name) const {
        for (const auto& c : columns) {
            if (c.name == col_name) return &c;
        }
        return nullptr;
    }
};

struct RowData {
    std::vector<std::string> column_names;
    std::vector<ColumnValue> values;

    const ColumnValue* find(const std::string& name) const {
        for (size_t i = 0; i < column_names.size(); ++i) {
            if (column_names[i] == name) return &values[i];
        }
        return nullptr;
    }
};

enum class LinkState {
    Starting,
    Running,
    Paused,
    Syncing,      // reconciling both nodes
    NeedsDecision, // both nodes differ and nothing says which one is right
    Elsewhere,    // another process attends both nodes
    Reconnecting,
    Error,
    Stopped
};

inline std::string to_string(LinkState s) {
    switch (s) {
        case LinkState::Starting:      return "STARTING";
        case LinkState::Running:       return "RUNNING";
        case LinkState::Paused:        return "PAUSED";
        case LinkState::Syncing:       return "SYNCING";
        case LinkState::NeedsDecision: return "NEEDS_DECISION";
        case LinkState::Elsewhere:     return "ELSEWHERE";
        case LinkState::Reconnecting:  return "RECONNECTING";
        case LinkState::Error:         return "ERROR";
        case LinkState::Stopped:       return "STOPPED";
    }
    return "UNKNOWN";
}

struct LinkStatus {
    std::string id, description, source, target;
    LinkState state = LinkState::Starting;
    std::string source_engine, target_engine;
    std::string note;           // what the state means for the operator
    std::string last_error;
    std::string last_sync_utc;
    int64_t sealed = 0;         // last batch numbered in the source
    int64_t cursor = 0;         // last batch applied in the target
    int64_t pending = 0;        // rows still to be sent
    int64_t owed = 0;           // rows that could not be applied yet
    int64_t owed_with_error = 0;
    int64_t open_conflicts = 0; // conflicts that somebody has to look at
    uint64_t applied = 0;
    uint64_t known = 0;
    uint64_t conflicts = 0;
    uint64_t parents = 0;
    uint64_t batches = 0;
    uint64_t reconnects = 0;
    double last_batch_ms = 0.0;
};

struct NodeStatus {
    std::string id, engine;
    bool connected = false;
    bool events = false;        // Firebird tells about new changes; otherwise they are looked for
    std::string last_error;
    int64_t clock_error_ms = 0; // difference between its clock and UTC
    int64_t sealed = 0;         // last batch numbered
};

// A row that a target could not apply yet.
struct OwedRow {
    std::string node, link, table, key;
    int link_number = 0, table_number = 0;
    std::string key_hex;        // identifies the row together with both numbers
    int attempts = 0;
    int error_code = 0;
    std::string error;
    int64_t since_ms = 0, next_ms = 0;
};

// An edit that lost against another one made without knowing about it.
struct ConflictRow {
    std::string node, link, table, key;
    int64_t id = 0;
    int64_t won_ms = 0, lost_ms = 0; // when each edit was made
    std::string winner, loser;       // nodes
    std::string lost_row;            // JSON; empty when what lost was a deletion
    std::string charset;
    char status = 'N';               // N noted, O open, R resolved
    int64_t at_ms = 0;
};

} // namespace petrelmesh
