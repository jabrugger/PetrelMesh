#pragma once

#include "core/types.hpp"
#include "engine/schema_mapping.hpp"
#include "fb/fb_connection.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace petrelmesh {

// Where the digests are computed. Servers needs Firebird 4+ and equal charsets, and falls back to Client.
// Servers sends almost nothing over the network but costs them several times more CPU, so Auto only chooses it
// when round trips are slow or the table has BLOBs, which need extra round trips per row.
enum class DigestPlace { Auto, Servers, Client };

struct CompareOptions {
    std::string table;           // empty => every table of the link
    int recheck_rounds = 3;      // 0 => report the first read as is
    int recheck_wait_ms = 5000;  // time given to replication before looking at a differing row again
    size_t max_diffs = 1000;     // per table; the comparison of that table stops there
    DigestPlace digests = DigestPlace::Auto;
};

enum class DiffKind { OnlySource, OnlyTarget, Different };

struct RowDiff {
    DiffKind kind = DiffKind::Different;
    std::string key;                  // printable, e.g. "ID=5, COD=A"
    std::vector<std::string> columns; // source names of the columns that differ (DiffKind::Different)
    bool moving = false;              // was still being written on every look, so the difference is not conclusive
};

struct TableCompareResult {
    std::string source_table;
    std::string target_table;
    std::string skipped;                      // reason; empty when the table was compared
    std::vector<std::string> ignored_columns; // source columns that this link does not replicate
    bool server_side = false;
    uint64_t source_rows = 0;
    uint64_t target_rows = 0;
    uint64_t in_transit = 0;     // differed at first and became equal on their own
    uint64_t duplicate_keys = 0; // only possible with pk_columns that are not really unique
    bool truncated = false;      // max_diffs reached: there may be more
    std::vector<RowDiff> diffs;
};

// Compares the rows that `link` replicates, on both nodes. Only reads.
//
// Each side is read once per table and reduced to one digest per group of keys; only the groups that differ are read
// again, row by row. A digest may differ for equal rows (they are then found equal row by row) but never the other way
// round. The HASH function of Firebird 3 cannot promise that, which is why it is not used.
class NodeComparer {
public:
    static std::vector<TableCompareResult> run(FbConnection& src, FbConnection& dst, const LinkConfig& link,
                                               const CompareOptions& opt = {});

    // Calls `fn` for every row of `table` that differs, with the result of `source_key_sql` and `target_key_sql` for
    // it; one of them is null when the row exists in one side only. `fn` returns false to stop.
    static void differences(FbConnection& src, FbConnection& dst, const SchemaMapping& schema, const std::string& table,
                            const std::string& source_key_sql, const std::string& target_key_sql,
                            const std::function<bool(const std::string*, const std::string*)>& fn);
};

} // namespace petrelmesh
