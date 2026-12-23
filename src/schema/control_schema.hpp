#pragma once

#include "core/types.hpp"
#include "fb/fb_connection.hpp"

#include <cstdint>
#include <map>
#include <string>

namespace petrelmesh {

// The REPL_* tables that PetrelMesh keeps in every node.
class ControlSchema {
public:
    // Creates what is missing. `node_name` is the id of the node in the configuration.
    static void install(FbConnection& conn, const std::string& node_name);
    static bool is_installed(FbConnection& conn);

    // Creates the replication user if it does not exist and gives it access to the control tables. Best effort: what
    // fails is logged.
    static void ensure_replication_user(FbConnection& conn, const std::string& user, const std::string& password);

    // Longest row key that this database can index.
    static int max_key_bytes(FbConnection& conn);

    // Tables are known by a number inside a node, to keep keys and indexes short.
    struct TableEntry {
        int number = 0;
        std::string key_format; // changes when the key stops being computed in the same way
    };
    static std::map<std::string, TableEntry> tables(FbConnection& conn);
    // Assigns a number on first use and records the key format.
    static int register_table(FbConnection& conn, const std::string& table, const std::string& key_format);

    // A number that no other node has and that grows with time: between two identities, the smaller one is older.
    static int64_t new_identity();
};

int64_t utc_now_ms();

} // namespace petrelmesh
