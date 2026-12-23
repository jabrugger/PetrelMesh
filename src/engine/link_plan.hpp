#pragma once

#include "core/types.hpp"
#include "engine/schema_mapping.hpp"
#include "fb/fb_connection.hpp"
#include "schema/row_key.hpp"

#include <map>
#include <string>
#include <utility>
#include <vector>

namespace petrelmesh {

// How one table travels through a link.
struct TablePlan {
    std::string source, target;
    int source_number = 0, target_number = 0; // REPL_TABLE of each node
    RowKey source_key, target_key;
    bool same_key = false;                    // the key needs no conversion
    ConflictPolicy policy = ConflictPolicy::Newest;
    std::vector<std::string> source_columns, target_columns;
    bool can_reinsert = false;                // deleting and inserting a row again has no effect on other tables

    // A foreign key of the target whose parent travels through this link too.
    struct Parent {
        size_t table = 0;                       // position in LinkPlan::tables
        std::vector<size_t> columns;            // positions in source_columns
        std::vector<std::string> parent_columns; // in the source
    };
    std::vector<Parent> parents;

    std::string load_sql;   // into REPL_IN: N, key parts (or the whole key), VER, NODE, BASE_VER, BASE_NODE, FORCED
    std::string upsert_sql; // one parameter per column
    std::string insert_sql;
    std::string delete_sql; // this one and the next take target_key.exact_params()
    std::string target_row_sql;
    std::string to_source_key_sql; // key of the source from the parts of a target key
    std::string to_target_key_sql; // and the other way round
    size_t rows_per_read = 1;
    std::string rows_sql;   // key and columns of up to rows_per_read rows, by the parts of their source keys
};

struct LinkPlan {
    std::vector<TablePlan> tables; // parents before children
    std::map<int, size_t> by_source, by_target;
    std::vector<std::pair<std::string, std::string>> problems; // table and why it does not replicate
    SchemaMapping schema;
    std::string charset; // of both connections

    // By the number of each table in the source: a summary of where it goes and with which key and columns. When it
    // changes, there may be rows that were edited before and that nobody will send again.
    std::map<int, int64_t> scope() const;

    // `reverse` is the link in the opposite direction, if there is one: what it declares one_way does not come back.
    static LinkPlan build(FbConnection& src, FbConnection& dst, const LinkConfig& link, const LinkConfig* reverse,
                          const std::string& source_charset, const std::string& target_charset,
                          const std::string& connection_charset);
};

// Charset of the text that a node keeps in columns without one: that of the database or, failing that, the one the node
// is configured with.
std::string node_charset(FbConnection& conn, const NodeConfig& node);

} // namespace petrelmesh
