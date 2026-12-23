#include "engine/schema_mapping.hpp"
#include "core/logger.hpp"
#include "fb/fb_metadata.hpp"
#include "fb/fb_values.hpp"

#include <algorithm>
#include <cctype>
#include <set>
#include <sstream>
#include <stdexcept>

namespace petrelmesh {

namespace {

std::string to_upper(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

std::map<std::string, TableMeta>::const_iterator find_table_ci(
    const std::map<std::string, TableMeta>& tables,
    const std::string& name)
{
    auto it = tables.find(name);
    if (it != tables.end()) return it;
    const std::string up = to_upper(name);
    for (auto tit = tables.begin(); tit != tables.end(); ++tit) {
        if (to_upper(tit->first) == up) return tit;
    }
    return tables.end();
}

std::string quote_id(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"') out += "\"\"";
        else out.push_back(c);
    }
    out.push_back('"');
    return out;
}

} // namespace

void SchemaMapping::load(FbConnection& src, FbConnection& dst, const LinkConfig& link) {
    src_tables = FbMetadataReader::read_all_tables_meta(src);
    dst_tables = FbMetadataReader::read_all_tables_meta(dst);
    rules_by_src.clear();
    for (const auto& r : link.tables) {
        rules_by_src[to_upper(r.source_table)] = r;
    }

    std::set<std::string> excluded_up;
    for (const auto& ex : link.exclude_tables) {
        excluded_up.insert(to_upper(ex));
    }

    for (const auto& r : link.tables) {
        if (excluded_up.count(to_upper(r.source_table)) > 0) {
            continue;
        }
        auto sit = find_table_ci(src_tables, r.source_table);
        if (sit == src_tables.end()) {
            throw std::runtime_error("Configured source table '" + r.source_table +
                                     "' not found on source node for link '" + link.id + "'");
        }
        const std::string& actual_src = sit->first;
        const std::string dst_tbl = target_table_for(actual_src);
        auto dit = find_table_ci(dst_tables, dst_tbl);
        if (dit == dst_tables.end()) {
            throw std::runtime_error("Configured target table '" + dst_tbl +
                                     "' (mapped from '" + actual_src + "') not found on destination for link '" +
                                     link.id + "'");
        }
        auto src_pks = src_pk_cols(actual_src);
        if (src_pks.empty()) {
            throw std::runtime_error("Configured table '" + actual_src +
                                     "' has no primary key on source for link '" + link.id + "'");
        }
        auto dst_pks = dst_pk_cols(actual_src);
        for (const auto& dpk : dst_pks) {
            if (dit->second.find_column(dpk) == nullptr) {
                throw std::runtime_error("Mapped PK column '" + dst_tbl + "." + dpk +
                                         "' not found on destination for link '" + link.id + "'");
            }
        }
        if (src_select_cols(actual_src).empty()) {
            throw std::runtime_error("Configured table '" + actual_src +
                                     "' has no matching selectable columns on destination '" + dst_tbl +
                                     "' for link '" + link.id + "'");
        }
    }
}

std::string SchemaMapping::target_table_for(const std::string& src_table) const {
    auto it = rules_by_src.find(to_upper(src_table));
    if (it != rules_by_src.end() && !it->second.target_table.empty()) {
        return it->second.target_table;
    }
    return src_table;
}

std::string SchemaMapping::target_col_for(const std::string& src_table, const std::string& src_col) const {
    auto it = rules_by_src.find(to_upper(src_table));
    if (it != rules_by_src.end()) {
        std::string col_up = to_upper(src_col);
        for (const auto& [k, v] : it->second.column_map) {
            if (to_upper(k) == col_up && !v.empty()) {
                return v;
            }
        }
    }
    return src_col;
}

std::vector<std::string> SchemaMapping::src_pk_cols(const std::string& src_table) const {
    auto it = rules_by_src.find(to_upper(src_table));
    if (it != rules_by_src.end() && !it->second.pk_columns.empty()) {
        return it->second.pk_columns;
    }
    auto tit = src_tables.find(src_table);
    if (tit != src_tables.end()) return tit->second.pk_columns;
    return {};
}

std::vector<std::string> SchemaMapping::dst_pk_cols(const std::string& src_table) const {
    auto pks = src_pk_cols(src_table);
    for (auto& c : pks) c = target_col_for(src_table, c);
    return pks;
}

std::vector<std::string> SchemaMapping::src_select_cols(const std::string& src_table) const {
    auto tit = src_tables.find(src_table);
    if (tit == src_tables.end()) return {};

    const TableRule* rule = nullptr;
    auto rit = rules_by_src.find(to_upper(src_table));
    if (rit != rules_by_src.end()) rule = &rit->second;

    std::vector<std::string> rule_cols_up;
    if (rule) {
        for (const auto& rc : rule->columns) rule_cols_up.push_back(to_upper(rc));
    }
    bool all_cols = !rule || rule_cols_up.empty() ||
                    (rule_cols_up.size() == 1 && rule_cols_up[0] == "*");

    std::string dst_tbl = target_table_for(src_table);
    auto dtit = dst_tables.find(dst_tbl);
    if (dtit == dst_tables.end()) {
        Logger::instance().warn("Schema", "Target table '" + dst_tbl + "' not found on destination (mapped from '" + src_table + "')");
        return {};
    }

    std::vector<std::string> cols;
    for (const auto& cm : tit->second.columns) {
        if (cm.computed) continue;
        if (all_cols || std::find(rule_cols_up.begin(), rule_cols_up.end(), to_upper(cm.name)) != rule_cols_up.end()) {
            // Also verify column exists on destination
            std::string dst_col = target_col_for(src_table, cm.name);
            if (dtit->second.find_column(dst_col) != nullptr) {
                cols.push_back(cm.name);
            } else {
                Logger::instance().warn("Schema", "Omitting column '" + src_table + "." + cm.name +
                                        "' (missing on destination '" + dst_tbl + "." + dst_col + "')");
            }
        }
    }
    return cols;
}

std::vector<std::string> SchemaMapping::dst_cols_for(const std::string& src_table, const std::vector<std::string>& src_cols) const {
    std::vector<std::string> out;
    out.reserve(src_cols.size());
    for (const auto& c : src_cols) {
        out.push_back(target_col_for(src_table, c));
    }
    return out;
}

std::string SchemaMapping::find_src_table_by_dst(const std::string& dst_table) const {
    std::string up_dst = to_upper(dst_table);
    for (const auto& [src_up, rule] : rules_by_src) {
        if (!rule.target_table.empty() && to_upper(rule.target_table) == up_dst) {
            return rule.source_table;
        }
    }
    if (src_tables.find(dst_table) != src_tables.end()) return dst_table;
    return dst_table;
}

std::string SchemaMapping::find_src_col_by_dst(const std::string& src_table, const std::string& dst_col) const {
    std::string up_dst_col = to_upper(dst_col);
    auto rit = rules_by_src.find(to_upper(src_table));
    if (rit != rules_by_src.end()) {
        for (const auto& [s_col, d_col] : rit->second.column_map) {
            if (to_upper(d_col) == up_dst_col) {
                return s_col;
            }
        }
    }
    auto tit = src_tables.find(src_table);
    if (tit != src_tables.end()) {
        for (const auto& cm : tit->second.columns) {
            if (to_upper(cm.name) == up_dst_col) return cm.name;
        }
    }
    return dst_col;
}

std::vector<std::string> topological_sort_tables(const std::map<std::string, TableMeta>& tables) {
    std::map<std::string, std::set<std::string>> children; // parent -> children
    std::map<std::string, int> in_degree;

    for (const auto& [name, _] : tables) {
        in_degree[name] = 0;
    }

    for (const auto& [name, meta] : tables) {
        std::set<std::string> distinct_parents;
        for (const auto& fk : meta.foreign_keys) {
            if (fk.ref_table_name == name) continue; // ignore self-FK
            if (tables.count(fk.ref_table_name) == 0) continue; // parent outside subset
            distinct_parents.insert(fk.ref_table_name);
        }
        in_degree[name] = static_cast<int>(distinct_parents.size());
        for (const auto& p : distinct_parents) {
            children[p].insert(name);
        }
    }

    std::set<std::string> ready;
    for (const auto& [name, deg] : in_degree) {
        if (deg == 0) ready.insert(name);
    }

    std::vector<std::string> order;
    order.reserve(tables.size());
    std::set<std::string> emitted;

    while (!ready.empty()) {
        std::string cur = *ready.begin();
        ready.erase(ready.begin());
        order.push_back(cur);
        emitted.insert(cur);

        for (const auto& ch : children[cur]) {
            if (--in_degree[ch] == 0) {
                ready.insert(ch);
            }
        }
    }

    // Append any remaining tables participating in mutual FK cycles deterministically
    for (const auto& [name, _] : tables) {
        if (emitted.count(name) == 0) {
            order.push_back(name);
        }
    }
    return order;
}

} // namespace petrelmesh
