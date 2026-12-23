#pragma once

#include "core/types.hpp"
#include "fb/fb_connection.hpp"

#include <map>
#include <set>
#include <string>
#include <vector>

namespace petrelmesh {

struct SchemaMapping {
    std::map<std::string, TableMeta> src_tables;
    std::map<std::string, TableMeta> dst_tables;
    std::map<std::string, TableRule> rules_by_src;

    void load(FbConnection& src, FbConnection& dst, const LinkConfig& link);

    std::string target_table_for(const std::string& src_table) const;
    std::string target_col_for(const std::string& src_table, const std::string& src_col) const;
    std::vector<std::string> src_pk_cols(const std::string& src_table) const;
    std::vector<std::string> dst_pk_cols(const std::string& src_table) const;
    std::vector<std::string> src_select_cols(const std::string& src_table) const;
    std::vector<std::string> dst_cols_for(const std::string& src_table, const std::vector<std::string>& src_cols) const;
    std::string find_src_table_by_dst(const std::string& dst_table) const;
    std::string find_src_col_by_dst(const std::string& src_table, const std::string& dst_col) const;
};

// Orders tables topologically so FK parent tables appear before child tables.
// Self-referencing FKs are ignored and cyclic tables are appended deterministically.
std::vector<std::string> topological_sort_tables(const std::map<std::string, TableMeta>& tables);

} // namespace petrelmesh
