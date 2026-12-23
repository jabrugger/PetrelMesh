#pragma once

#include "core/types.hpp"

#include <string>
#include <vector>

namespace petrelmesh {

// Resolves optional `env:VAR_NAME` indirection for passwords and tokens.
std::string resolve_secret_value(const std::string& raw);

// True for localhost, ::1 and strict IPv4 127.a.b.c addresses.
bool is_loopback_host(const std::string& host);

// The enabled link that goes from the target of `link` to its source, if there is one.
const LinkConfig* find_reverse_link(const AppConfig& cfg, const LinkConfig& link);

// Policy of `link` for one of its source tables.
ConflictPolicy policy_of(const LinkConfig& link, const std::string& source_table);

void validate_config(const AppConfig& cfg);
AppConfig load_config_toml(const std::string& file_path);
AppConfig parse_config_toml(const std::string& toml_text);
std::string serialize_config_toml(const AppConfig& cfg);
void save_config_toml(const AppConfig& cfg, const std::string& file_path);

} // namespace petrelmesh
