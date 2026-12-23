#pragma once

#include "core/types.hpp"
#include "fb/fb_connection.hpp"

#include <map>
#include <string>
#include <vector>

namespace petrelmesh {

class FbMetadataReader {
public:
    static std::vector<std::string> list_user_tables(FbConnection& conn);
    static TableMeta read_table_meta(FbConnection& conn, const std::string& table_name);
    static std::map<std::string, TableMeta> read_all_tables_meta(FbConnection& conn);
    static std::vector<TriggerInfo> list_user_triggers(FbConnection& conn, const std::string& table_name = "");
    static bool table_exists(FbConnection& conn, const std::string& table_name);
    static bool generator_exists(FbConnection& conn, const std::string& gen_name);
};

} // namespace petrelmesh
