#pragma once

#include "core/types.hpp"
#include "fb/fb_connection.hpp"
#include "schema/row_key.hpp"

#include <map>
#include <string>
#include <vector>

namespace petrelmesh {

// A table whose changes a node has to capture, because it sends or receives it.
struct CapturedTable {
    std::string name;                 // as in the database
    std::vector<std::string> key;     // key columns
    std::vector<std::string> columns; // columns that some link replicates; empty means all of them
    std::string problem;              // why it cannot be replicated; empty when it can
};

class Capture {
public:
    // Tables of `node_id` that take part in some link, whether it is the source or the target.
    // The target needs its triggers too: without them its own edits would be overwritten without noticing.
    static std::vector<CapturedTable> tables_of(const AppConfig& cfg, const std::string& node_id,
                                                const std::map<std::string, TableMeta>& schema, int max_key_bytes);

    // The trigger writes down which row changed, with an INSERT that cannot collide with any other transaction.
    // While PetrelMesh applies, only the exact change being applied is skipped: what a cascade or another trigger
    // does as a consequence is a local change like any other.
    static std::string trigger_ddl(const TableMeta& table, const RowKey& key, int number, int engine_major,
                                   const std::vector<std::string>& columns, bool post_event);
    static std::string trigger_name(int number) { return "REPL_CAP_" + std::to_string(number); }
    // Identifies how the key is computed.
    static std::string key_format(const RowKey& key);

    struct Result {
        int installed = 0;
        int changed = 0; // created or altered now; the others were already right
        std::vector<CapturedTable> problems; // their changes will not replicate
    };
    // Creates or updates the triggers of `tables` and removes those of tables that no longer replicate.
    static Result install(FbConnection& conn, const std::map<std::string, TableMeta>& schema,
                          const std::vector<CapturedTable>& tables, bool post_event);
};

inline constexpr const char* kCaptureEvent = "REPL_CAPTURE";

} // namespace petrelmesh
