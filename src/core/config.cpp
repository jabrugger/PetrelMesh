#include "core/config.hpp"
#include "core/logger.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <process.h>
#include <windows.h>
#else
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace petrelmesh {

namespace {

std::string trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n')) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n')) {
        --end;
    }
    return s.substr(start, end - start);
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string strip_toml_comment(const std::string& line) {
    bool in_dq = false;
    bool in_sq = false;
    bool escaped = false;
    for (size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (in_dq) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                in_dq = false;
            }
        } else if (in_sq) {
            if (c == '\'') in_sq = false;
        } else {
            if (c == '"') in_dq = true;
            else if (c == '\'') in_sq = true;
            else if (c == '#') return line.substr(0, i);
        }
    }
    return line;
}

std::string unescape_toml_string(const std::string& raw) {
    std::string s = trim(raw);
    if (s.size() >= 2 && s.front() == '\'' && s.back() == '\'') {
        return s.substr(1, s.size() - 2);
    }
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        std::string out;
        out.reserve(s.size());
        for (size_t i = 1; i + 1 < s.size(); ++i) {
            char c = s[i];
            if (c == '\\' && i + 2 < s.size()) {
                char n = s[++i];
                switch (n) {
                    case '\\': out.push_back('\\'); break;
                    case '"':  out.push_back('"'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    default:   out.push_back(n); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return out;
    }
    return s;
}

bool parse_toml_bool(const std::string& raw) {
    std::string s = trim(raw);
    if (s == "true") return true;
    if (s == "false") return false;
    throw ConfigError("Invalid boolean value in TOML: " + s);
}

int parse_toml_int(const std::string& raw) {
    std::string s = trim(raw);
    if (s.empty()) throw ConfigError("Empty integer value in TOML");
    try {
        size_t idx = 0;
        int val = std::stoi(s, &idx);
        if (idx != s.size()) {
            throw ConfigError("Trailing characters in TOML integer: " + s);
        }
        return val;
    } catch (const ConfigError&) {
        throw;
    } catch (...) {
        throw ConfigError("Invalid integer value in TOML: " + s);
    }
}

std::vector<std::string> parse_toml_string_array(const std::string& raw) {
    std::string s = trim(raw);
    if (s.size() < 2 || s.front() != '[' || s.back() != ']') {
        throw ConfigError("Invalid array value in TOML: " + s);
    }
    std::string inner = trim(s.substr(1, s.size() - 2));
    std::vector<std::string> result;
    if (inner.empty()) return result;

    bool in_dq = false, in_sq = false, escaped = false;
    size_t start = 0;
    for (size_t i = 0; i <= inner.size(); ++i) {
        char c = (i < inner.size()) ? inner[i] : ',';
        if (in_dq) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') in_dq = false;
        } else if (in_sq) {
            if (c == '\'') in_sq = false;
        } else {
            if (c == '"') in_dq = true;
            else if (c == '\'') in_sq = true;
            else if (c == ',') {
                std::string elem = trim(inner.substr(start, i - start));
                if (!elem.empty()) {
                    result.push_back(unescape_toml_string(elem));
                }
                start = i + 1;
            }
        }
    }
    return result;
}

std::map<std::string, std::string> parse_toml_inline_map(const std::string& raw) {
    std::string s = trim(raw);
    if (s.size() < 2 || s.front() != '{' || s.back() != '}') {
        throw ConfigError("Invalid inline table in TOML: " + s);
    }
    std::string inner = trim(s.substr(1, s.size() - 2));
    std::map<std::string, std::string> result;
    if (inner.empty()) return result;

    bool in_dq = false, in_sq = false, escaped = false;
    size_t start = 0;
    for (size_t i = 0; i <= inner.size(); ++i) {
        char c = (i < inner.size()) ? inner[i] : ',';
        if (in_dq) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') in_dq = false;
        } else if (in_sq) {
            if (c == '\'') in_sq = false;
        } else {
            if (c == '"') in_dq = true;
            else if (c == '\'') in_sq = true;
            else if (c == ',') {
                std::string pair_str = trim(inner.substr(start, i - start));
                if (!pair_str.empty()) {
                    auto eq = pair_str.find('=');
                    if (eq == std::string::npos) {
                        throw ConfigError("Missing '=' in inline table: " + pair_str);
                    }
                    std::string k = unescape_toml_string(pair_str.substr(0, eq));
                    std::string v = unescape_toml_string(pair_str.substr(eq + 1));
                    result[k] = v;
                }
                start = i + 1;
            }
        }
    }
    return result;
}

int bracket_balance(const std::string& s) {
    int bal = 0;
    bool in_dq = false, in_sq = false, escaped = false;
    for (char c : s) {
        if (in_dq) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') in_dq = false;
        } else if (in_sq) {
            if (c == '\'') in_sq = false;
        } else {
            if (c == '"') in_dq = true;
            else if (c == '\'') in_sq = true;
            else if (c == '[' || c == '{') ++bal;
            else if (c == ']' || c == '}') --bal;
        }
    }
    return bal;
}

std::string toml_quote(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"':  out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:   out.push_back(c); break;
        }
    }
    out.push_back('"');
    return out;
}

} // namespace

AppConfig parse_config_toml(const std::string& toml_text) {
    AppConfig cfg;
    std::istringstream iss(toml_text);
    std::string line;
    std::string section;

    // Strip UTF-8 BOM if present
    std::string text_copy = toml_text;
    if (text_copy.size() >= 3 &&
        static_cast<unsigned char>(text_copy[0]) == 0xEF &&
        static_cast<unsigned char>(text_copy[1]) == 0xBB &&
        static_cast<unsigned char>(text_copy[2]) == 0xBF) {
        text_copy.erase(0, 3);
    }
    iss.str(text_copy);

    while (std::getline(iss, line)) {
        std::string clean = trim(strip_toml_comment(line));
        if (clean.empty()) continue;

        if (clean.size() >= 4 && clean.substr(0, 2) == "[[" && clean.substr(clean.size() - 2) == "]]") {
            section = trim(clean.substr(2, clean.size() - 4));
            if (section == "nodes") {
                cfg.nodes.emplace_back();
            } else if (section == "links") {
                cfg.links.emplace_back();
            } else if (section == "links.tables") {
                if (cfg.links.empty()) {
                    throw ConfigError("[[links.tables]] appeared before any [[links]]");
                }
                cfg.links.back().tables.emplace_back();
            } else {
                throw ConfigError("Unknown TOML array section: [[" + section + "]]");
            }
            continue;
        }

        if (clean.front() == '[' && clean.back() == ']') {
            section = trim(clean.substr(1, clean.size() - 2));
            if (section == "nodes" || section == "links" || section == "links.tables") {
                throw ConfigError("Use array-of-tables syntax [[" + section + "]] instead of [" + section + "]");
            }
            continue;
        }

        auto eq = clean.find('=');
        if (eq == std::string::npos) {
            throw ConfigError("Expected key = value in TOML line: " + clean);
        }
        std::string key = trim(clean.substr(0, eq));
        std::string val = trim(clean.substr(eq + 1));

        // Support multi-line arrays / inline tables
        while (bracket_balance(val) > 0 && std::getline(iss, line)) {
            std::string next_clean = trim(strip_toml_comment(line));
            if (!next_clean.empty()) {
                val += " " + next_clean;
            }
        }

        if (section == "general") {
            if (key == "instance_name") cfg.general.instance_name = unescape_toml_string(val);
            else if (key == "gc_interval_sec") cfg.general.gc_interval_sec = parse_toml_int(val);
            else if (key == "retention_days") cfg.general.retention_days = parse_toml_int(val);
            else if (key == "max_offline_days") cfg.general.max_offline_days = parse_toml_int(val);
            else if (key == "clock_warn_sec") cfg.general.clock_warn_sec = parse_toml_int(val);
            else if (key == "clock_max_sec") cfg.general.clock_max_sec = parse_toml_int(val);
            else if (key == "use_events") cfg.general.use_events = parse_toml_bool(val);
            else if (key == "fbclient_path") cfg.general.fbclient_path = unescape_toml_string(val);
            else Logger::instance().warn("Config", "Unknown key '" + key + "' in [general]");
        } else if (section == "web") {
            if (key == "enabled") cfg.web.enabled = parse_toml_bool(val);
            else if (key == "host") cfg.web.host = unescape_toml_string(val);
            else if (key == "port") cfg.web.port = parse_toml_int(val);
            else if (key == "auth_token") cfg.web.auth_token = unescape_toml_string(val);
            else if (key == "public_url") cfg.web.public_url = trim(unescape_toml_string(val));
            else if (key == "language") {
                std::string lang = to_lower_ascii(trim(unescape_toml_string(val)));
                cfg.web.language = lang.empty() ? std::string("auto") : lang;
            }
            else Logger::instance().warn("Config", "Unknown key '" + key + "' in [web]");
        } else if (section == "logging") {
            if (key == "level") cfg.logging.level = unescape_toml_string(val);
            else if (key == "dir") cfg.logging.dir = unescape_toml_string(val);
            else if (key == "max_file_mb") cfg.logging.max_file_mb = parse_toml_int(val);
            else if (key == "max_files") cfg.logging.max_files = parse_toml_int(val);
            else Logger::instance().warn("Config", "Unknown key '" + key + "' in [logging]");
        } else if (section == "nodes") {
            if (cfg.nodes.empty()) throw ConfigError("Node property without [[nodes]]");
            auto& n = cfg.nodes.back();
            if (key == "id") n.id = unescape_toml_string(val);
            else if (key == "database") n.database = unescape_toml_string(val);
            else if (key == "user") n.user = unescape_toml_string(val);
            else if (key == "password") n.password = unescape_toml_string(val);
            else if (key == "sysdba_user") n.sysdba_user = unescape_toml_string(val);
            else if (key == "sysdba_password") n.sysdba_password = unescape_toml_string(val);
            else if (key == "charset") n.charset = unescape_toml_string(val);
            else if (key == "wire_crypt") n.wire_crypt = unescape_toml_string(val);
            else if (key == "auth_client") n.auth_client = unescape_toml_string(val);
            else if (key == "fbclient_path") n.fbclient_path = unescape_toml_string(val);
            else Logger::instance().warn("Config", "Unknown key '" + key + "' in [[nodes]]");
        } else if (section == "links") {
            if (cfg.links.empty()) throw ConfigError("Link property without [[links]]");
            auto& l = cfg.links.back();
            if (key == "id") l.id = unescape_toml_string(val);
            else if (key == "description") l.description = unescape_toml_string(val);
            else if (key == "source") l.source = unescape_toml_string(val);
            else if (key == "target") l.target = unescape_toml_string(val);
            else if (key == "enabled") l.enabled = parse_toml_bool(val);
            else if (key == "poll_interval_ms") l.poll_interval_ms = parse_toml_int(val);
            else if (key == "batch_size") l.batch_size = parse_toml_int(val);
            else if (key == "conflict") l.conflict = parse_conflict_policy(unescape_toml_string(val));
            else if (key == "initial_sync") l.initial_sync = parse_initial_sync(unescape_toml_string(val));
            else if (key == "fk_max_depth") l.fk_max_depth = parse_toml_int(val);
            else if (key == "use_batch_api") l.use_batch_api = parse_toml_bool(val);
            else if (key == "exclude_tables") l.exclude_tables = parse_toml_string_array(val);
            else Logger::instance().warn("Config", "Unknown key '" + key + "' in [[links]]");
        } else if (section == "links.tables") {
            if (cfg.links.empty() || cfg.links.back().tables.empty()) {
                throw ConfigError("Table rule property without [[links.tables]]");
            }
            auto& t = cfg.links.back().tables.back();
            if (key == "source_table") t.source_table = unescape_toml_string(val);
            else if (key == "target_table") t.target_table = unescape_toml_string(val);
            else if (key == "pk_columns") t.pk_columns = parse_toml_string_array(val);
            else if (key == "columns") t.columns = parse_toml_string_array(val);
            else if (key == "column_map") t.column_map = parse_toml_inline_map(val);
            else if (key == "conflict") t.conflict = parse_conflict_policy(unescape_toml_string(val));
            else Logger::instance().warn("Config", "Unknown key '" + key + "' in [[links.tables]]");
        } else {
            throw ConfigError("Property '" + key + "' outside recognized section [" + section + "]");
        }
    }

    validate_config(cfg);
    return cfg;
}

std::string resolve_secret_value(const std::string& raw) {
    if (raw.rfind("env:", 0) == 0) {
        std::string var_name = trim(raw.substr(4));
        if (var_name.empty()) return "";
        const char* val = std::getenv(var_name.c_str());
        if (!val) {
            Logger::instance().warn("Config", "Environment variable '" + var_name + "' is not set for env: secret");
            return "";
        }
        return std::string(val);
    }
    return raw;
}

bool is_loopback_host(const std::string& host) {
    std::string h = trim(host);
    for (char& c : h) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (h == "localhost" || h == "127.0.0.1" || h == "::1" || h == "[::1]") {
        return true;
    }
    // Strict IPv4 127.a.b.c check (rejects hostnames like "127.evil.com" or invalid octets)
    size_t start = 0;
    int octets[4]{};
    int idx = 0;
    while (start <= h.size() && idx < 4) {
        size_t dot = h.find('.', start);
        std::string part = (dot == std::string::npos) ? h.substr(start) : h.substr(start, dot - start);
        if (part.empty() || part.size() > 3) return false;
        int val = 0;
        for (char c : part) {
            if (c < '0' || c > '9') return false;
            val = val * 10 + (c - '0');
        }
        if (val < 0 || val > 255) return false;
        octets[idx++] = val;
        if (dot == std::string::npos) {
            start = h.size() + 1;
        } else {
            start = dot + 1;
            if (idx == 4) return false;
        }
    }
    return idx == 4 && start > h.size() && octets[0] == 127;
}

void validate_config(const AppConfig& cfg) {
    if (cfg.general.gc_interval_sec < 1) {
        throw ConfigError("general.gc_interval_sec must be >= 1");
    }
    if (cfg.general.retention_days < 1) {
        throw ConfigError("general.retention_days must be >= 1");
    }
    if (cfg.general.max_offline_days < 1) {
        throw ConfigError("general.max_offline_days must be >= 1");
    }
    if (cfg.general.clock_warn_sec < 1 || cfg.general.clock_max_sec < cfg.general.clock_warn_sec) {
        throw ConfigError("general.clock_warn_sec must be >= 1 and not greater than general.clock_max_sec");
    }
    if (cfg.web.port < 0 || cfg.web.port > 65535) {
        throw ConfigError("web.port must be in range 0..65535");
    }
    {
        const std::string lang = to_lower_ascii(trim(cfg.web.language));
        if (!lang.empty() && lang != "auto" && lang != "en" && lang != "es") {
            throw ConfigError("web.language must be one of: auto, en, es");
        }
    }
    if (cfg.web.enabled && cfg.web.auth_token.empty() && !is_loopback_host(cfg.web.host)) {
        throw ConfigError("web.auth_token is required when web.host ('" +
                          (cfg.web.host.empty() ? std::string("0.0.0.0") : cfg.web.host) +
                          "') is non-loopback");
    }
    if (!cfg.web.public_url.empty()) {
        const std::string url = to_lower_ascii(cfg.web.public_url);
        const size_t scheme = url.rfind("https://", 0) == 0 ? 8 : url.rfind("http://", 0) == 0 ? 7 : 0;
        if (scheme == 0 || url.size() == scheme || url.find_first_of("/?# *@", scheme) != std::string::npos) {
            throw ConfigError("web.public_url must be like https://panel.example.com, without a path");
        }
        if (cfg.web.enabled && cfg.web.auth_token.empty()) throw ConfigError("web.auth_token is required with web.public_url");
    }
    if (cfg.logging.max_file_mb <= 0) {
        throw ConfigError("logging.max_file_mb must be > 0");
    }
    if (cfg.logging.max_files <= 0) {
        throw ConfigError("logging.max_files must be > 0");
    }

    std::set<std::string> node_ids;
    for (const auto& n : cfg.nodes) {
        if (n.id.empty()) {
            throw ConfigError("A [[nodes]] entry is missing 'id'");
        }
        if (n.id.size() > 32) {
            throw ConfigError("Node id '" + n.id + "' exceeds the 32-character limit");
        }
        if (!node_ids.insert(n.id).second) {
            throw ConfigError("Duplicate node id: '" + n.id + "'");
        }
        if (n.database.empty()) {
            throw ConfigError("Node '" + n.id + "' is missing 'database'");
        }
        if (n.wire_crypt.find_first_of("\r\n") != std::string::npos) {
            throw ConfigError("Node '" + n.id + "' wire_crypt cannot contain CR or LF characters");
        }
        if (n.auth_client.find_first_of("\r\n") != std::string::npos) {
            throw ConfigError("Node '" + n.id + "' auth_client cannot contain CR or LF characters");
        }
    }

    std::set<std::string> link_ids;
    for (const auto& l : cfg.links) {
        if (l.id.empty()) {
            throw ConfigError("A [[links]] entry is missing 'id'");
        }
        if (l.id.size() > 64) {
            throw ConfigError("Link id '" + l.id + "' exceeds the 64-character limit");
        }
        if (!link_ids.insert(l.id).second) {
            throw ConfigError("Duplicate link id: '" + l.id + "'");
        }
        if (!cfg.find_node(l.source)) {
            throw ConfigError("Link '" + l.id + "' references unknown source node '" + l.source + "'");
        }
        if (!cfg.find_node(l.target)) {
            throw ConfigError("Link '" + l.id + "' references unknown target node '" + l.target + "'");
        }
        if (l.source == l.target) {
            throw ConfigError("Link '" + l.id + "' source and target must be different nodes");
        }
        if (l.poll_interval_ms <= 0) {
            throw ConfigError("Link '" + l.id + "' poll_interval_ms must be > 0");
        }
        if (l.batch_size <= 0) {
            throw ConfigError("Link '" + l.id + "' batch_size must be > 0");
        }
        if (l.fk_max_depth < 0) {
            throw ConfigError("Link '" + l.id + "' fk_max_depth must be >= 0");
        }

    }

    std::set<std::pair<std::string, std::string>> directions;
    for (const auto& l : cfg.links) {
        if (!l.enabled) continue;
        if (!directions.insert({l.source, l.target}).second) {
            throw ConfigError("There is more than one enabled link from '" + l.source + "' to '" + l.target + "'");
        }
    }
    for (const auto& l : cfg.links) {
        if (!l.enabled) continue;
        const LinkConfig* back = find_reverse_link(cfg, l);
        if (back && l.conflict == ConflictPolicy::OneWay && back->conflict == ConflictPolicy::OneWay && l.id < back->id) {
            throw ConfigError("Links '" + l.id + "' and '" + back->id + "' are both one_way: only one of them can send each table");
        }
        if (back && l.id < back->id && l.initial_sync != InitialSync::Ask && back->initial_sync != InitialSync::Ask &&
            (l.initial_sync == InitialSync::Replica || back->initial_sync == InitialSync::Replica)) {
            throw ConfigError("Links '" + l.id + "' and '" + back->id + "' contradict each other on initial_sync: leave 'ask' in the one that does not decide");
        }
        for (const auto& r : l.tables) {
            const std::string target = r.target_table.empty() ? r.source_table : r.target_table;
            if (back && r.conflict == ConflictPolicy::OneWay && policy_of(*back, target) == ConflictPolicy::OneWay) {
                throw ConfigError("Table " + r.source_table + " is one_way in both directions: links '" + l.id + "' and '" + back->id + "'");
            }
        }
        for (const auto& other : cfg.links) { // the source is not the only one that writes there
            if (!other.enabled || other.target != l.target || other.source == l.source) continue;
            const auto imposes = [](const LinkConfig& x) {
                return x.conflict == ConflictPolicy::OneWay ||
                       std::any_of(x.tables.begin(), x.tables.end(), [](const TableRule& r) { return r.conflict == ConflictPolicy::OneWay; });
            };
            if (imposes(l) && !imposes(other)) {
                Logger::instance().warn("Config", "Link '" + l.id + "' is one_way, but '" + l.target + "' also receives from '" + other.source +
                    "' through '" + other.id + "': if both carry the same table, the edits made in '" + other.source +
                    "' stay in '" + l.target + "'. Use one_way in the link from '" + l.target + "' to '" + other.source + "' too");
            }
        }
        for (const auto& t : l.tables) { // a row that arrives without some columns goes on with the old contents of those
            if (t.columns.empty() || t.columns == std::vector<std::string>{"*"}) continue;
            const std::string name = t.target_table.empty() ? t.source_table : t.target_table;
            for (const auto& next : cfg.links) {
                if (!next.enabled || next.source != l.target || next.target == l.source) continue;
                const auto rule = std::find_if(next.tables.begin(), next.tables.end(), [&](const TableRule& r) { return r.source_table == name; });
                const bool excluded = std::find(next.exclude_tables.begin(), next.exclude_tables.end(), name) != next.exclude_tables.end();
                if (excluded || (rule == next.tables.end() ? !next.tables.empty() : rule->columns == t.columns)) continue;
                Logger::instance().warn("Config", "Link '" + l.id + "' carries only some columns of '" + name + "', and '" + next.id +
                    "' passes that table on: '" + next.target + "' may keep old values in the others. Declare the same columns in both");
            }
        }
        // Without a way back, an edit made in the target that wins stays only there.
        if (!back && l.conflict != ConflictPolicy::OneWay) {
            Logger::instance().warn("Config",
                "Link '" + l.id + "' has no link back from '" + l.target + "' to '" + l.source + "': if '" + l.target +
                "' edits a replicated row, the edit may win there and never reach '" + l.source +
                "'. Add the opposite link, or use conflict = \"one_way\" to undo such edits");
        }
    }
}

ConflictPolicy policy_of(const LinkConfig& link, const std::string& source_table) {
    for (const auto& r : link.tables) {
        if (r.conflict && to_lower_ascii(r.source_table) == to_lower_ascii(source_table)) return *r.conflict;
    }
    return link.conflict;
}

const LinkConfig* find_reverse_link(const AppConfig& cfg, const LinkConfig& link) {
    for (const auto& l : cfg.links) {
        if (l.enabled && l.source == link.target && l.target == link.source) return &l;
    }
    return nullptr;
}

AppConfig load_config_toml(const std::string& file_path) {
    std::ifstream ifs(file_path, std::ios::binary);
    if (!ifs) {
        throw ConfigError("Cannot open configuration file: " + file_path);
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return parse_config_toml(oss.str());
}

std::string serialize_config_toml(const AppConfig& cfg) {
    std::ostringstream out;
    out << "# Configuracion generada por petrelmesh\n\n";
    out << "[general]\n";
    out << "instance_name = " << toml_quote(cfg.general.instance_name) << "\n";
    out << "gc_interval_sec = " << cfg.general.gc_interval_sec << "\n";
    out << "retention_days = " << cfg.general.retention_days << "\n";
    out << "max_offline_days = " << cfg.general.max_offline_days << "\n";
    out << "clock_warn_sec = " << cfg.general.clock_warn_sec << "\n";
    out << "clock_max_sec = " << cfg.general.clock_max_sec << "\n";
    out << "use_events = " << (cfg.general.use_events ? "true" : "false") << "\n";
    if (!cfg.general.fbclient_path.empty()) {
        out << "fbclient_path = " << toml_quote(cfg.general.fbclient_path) << "\n";
    }
    out << "\n[web]\n";
    out << "enabled = " << (cfg.web.enabled ? "true" : "false") << "\n";
    out << "host = " << toml_quote(cfg.web.host) << "\n";
    out << "port = " << cfg.web.port << "\n";
    out << "auth_token = " << toml_quote(cfg.web.auth_token) << "\n";
    if (!cfg.web.public_url.empty()) out << "public_url = " << toml_quote(cfg.web.public_url) << "\n";
    {
        std::string lang = to_lower_ascii(trim(cfg.web.language));
        if (lang.empty()) lang = "auto";
        out << "language = " << toml_quote(lang) << "\n";
    }

    out << "\n[logging]\n";
    out << "level = " << toml_quote(cfg.logging.level) << "\n";
    out << "dir = " << toml_quote(cfg.logging.dir) << "\n";
    out << "max_file_mb = " << cfg.logging.max_file_mb << "\n";
    out << "max_files = " << cfg.logging.max_files << "\n";

    for (const auto& n : cfg.nodes) {
        out << "\n[[nodes]]\n";
        out << "id = " << toml_quote(n.id) << "\n";
        out << "database = " << toml_quote(n.database) << "\n";
        out << "user = " << toml_quote(n.user) << "\n";
        out << "password = " << toml_quote(n.password) << "\n";
        out << "sysdba_user = " << toml_quote(n.sysdba_user) << "\n";
        out << "sysdba_password = " << toml_quote(n.sysdba_password) << "\n";
        out << "charset = " << toml_quote(n.charset) << "\n";
        out << "wire_crypt = " << toml_quote(n.wire_crypt) << "\n";
        if (!n.auth_client.empty()) {
            out << "auth_client = " << toml_quote(n.auth_client) << "\n";
        }
        if (!n.fbclient_path.empty()) {
            out << "fbclient_path = " << toml_quote(n.fbclient_path) << "\n";
        }
    }

    for (const auto& l : cfg.links) {
        out << "\n[[links]]\n";
        out << "id = " << toml_quote(l.id) << "\n";
        out << "description = " << toml_quote(l.description) << "\n";
        out << "source = " << toml_quote(l.source) << "\n";
        out << "target = " << toml_quote(l.target) << "\n";
        out << "enabled = " << (l.enabled ? "true" : "false") << "\n";
        out << "poll_interval_ms = " << l.poll_interval_ms << "\n";
        out << "batch_size = " << l.batch_size << "\n";
        out << "conflict = " << toml_quote(to_string(l.conflict)) << "\n";
        out << "initial_sync = " << toml_quote(to_string(l.initial_sync)) << "\n";
        out << "fk_max_depth = " << l.fk_max_depth << "\n";
        out << "use_batch_api = " << (l.use_batch_api ? "true" : "false") << "\n";
        if (!l.exclude_tables.empty()) {
            out << "exclude_tables = [";
            for (size_t i = 0; i < l.exclude_tables.size(); ++i) {
                if (i > 0) out << ", ";
                out << toml_quote(l.exclude_tables[i]);
            }
            out << "]\n";
        }
        for (const auto& t : l.tables) {
            out << "\n[[links.tables]]\n";
            out << "source_table = " << toml_quote(t.source_table) << "\n";
            if (!t.target_table.empty()) out << "target_table = " << toml_quote(t.target_table) << "\n";
            if (!t.pk_columns.empty()) {
                out << "pk_columns = [";
                for (size_t i = 0; i < t.pk_columns.size(); ++i) {
                    if (i > 0) out << ", ";
                    out << toml_quote(t.pk_columns[i]);
                }
                out << "]\n";
            }
            if (!t.columns.empty()) {
                out << "columns = [";
                for (size_t i = 0; i < t.columns.size(); ++i) {
                    if (i > 0) out << ", ";
                    out << toml_quote(t.columns[i]);
                }
                out << "]\n";
            }
            if (!t.column_map.empty()) {
                out << "column_map = { ";
                bool first = true;
                for (const auto& [k, v] : t.column_map) {
                    if (!first) out << ", ";
                    first = false;
                    out << toml_quote(k) << " = " << toml_quote(v);
                }
                out << " }\n";
            }
            if (t.conflict) out << "conflict = " << toml_quote(to_string(*t.conflict)) << "\n";
        }
    }
    return out.str();
}

void save_config_toml(const AppConfig& cfg, const std::string& file_path) {
    const std::string content = serialize_config_toml(cfg);
    fs::path target(file_path);
    std::error_code ec;
    fs::path parent = target.parent_path();
    if (!parent.empty()) {
        fs::create_directories(parent, ec);
    }
#ifdef _WIN32
    unsigned long pid = static_cast<unsigned long>(_getpid());
#else
    unsigned long pid = static_cast<unsigned long>(getpid());
#endif
    static std::atomic<uint64_t> g_tmp_seq{0};
    static std::mutex g_save_mu;
    std::lock_guard<std::mutex> save_lk(g_save_mu);

    fs::path tmp_path;
#ifdef _WIN32
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 16; ++attempt) {
        uint64_t seq = g_tmp_seq.fetch_add(1, std::memory_order_relaxed);
        fs::path cand = target;
        cand += ".tmp." + std::to_string(pid) + "." + std::to_string(seq);
        std::wstring wcand = cand.wstring();
        h = CreateFileW(wcand.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            tmp_path = std::move(cand);
            break;
        }
        DWORD err = GetLastError();
        if (err != ERROR_FILE_EXISTS) {
            throw ConfigError("Cannot create temporary configuration file '" + cand.string() +
                              "' (Win32 error " + std::to_string(err) + ")");
        }
    }
    if (h == INVALID_HANDLE_VALUE) {
        throw ConfigError("Failed to allocate unique temporary configuration file for '" + file_path + "'");
    }

    size_t written = 0;
    while (written < content.size()) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(content.size() - written, 1024u * 1024u));
        DWORD n = 0;
        if (!WriteFile(h, content.data() + written, chunk, &n, nullptr) || n == 0) {
            DWORD err = GetLastError();
            CloseHandle(h);
            fs::remove(tmp_path, ec);
            throw ConfigError("Failed writing temporary configuration file '" + tmp_path.string() +
                              "' (Win32 error " + std::to_string(err) + ")");
        }
        written += static_cast<size_t>(n);
    }
    if (!FlushFileBuffers(h)) {
        DWORD err = GetLastError();
        CloseHandle(h);
        fs::remove(tmp_path, ec);
        throw ConfigError("Failed flushing temporary configuration file '" + tmp_path.string() +
                          "' (Win32 error " + std::to_string(err) + ")");
    }
    CloseHandle(h);

    std::wstring wtmp = tmp_path.wstring();
    std::wstring wdst = target.wstring();
    // An antivirus or an editor may have the file open for an instant.
    DWORD err = 0;
    for (int attempt = 0; attempt < 40; ++attempt) {
        err = MoveFileExW(wtmp.c_str(), wdst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) ? 0 : GetLastError();
        if (err != ERROR_ACCESS_DENIED && err != ERROR_SHARING_VIOLATION && err != ERROR_LOCK_VIOLATION) break;
        Sleep(50);
    }
    if (err != 0) {
        fs::remove(tmp_path, ec);
        throw ConfigError("Cannot replace configuration file '" + file_path + "' (Win32 error " + std::to_string(err) + ")");
    }
#else
    int fd = -1;
    for (int attempt = 0; attempt < 16; ++attempt) {
        uint64_t seq = g_tmp_seq.fetch_add(1, std::memory_order_relaxed);
        fs::path cand = target;
        cand += ".tmp." + std::to_string(pid) + "." + std::to_string(seq);
        fd = ::open(cand.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) {
            tmp_path = std::move(cand);
            break;
        }
        if (errno != EEXIST) {
            int e = errno;
            throw ConfigError("Cannot create temporary configuration file '" + cand.string() + "': " + std::strerror(e));
        }
    }
    if (fd < 0) {
        throw ConfigError("Failed to allocate unique temporary configuration file for '" + file_path + "'");
    }
    if (::fchmod(fd, 0600) != 0) {
        int e = errno;
        ::close(fd);
        fs::remove(tmp_path, ec);
        throw ConfigError("Cannot set 0600 permissions on temporary configuration file '" + tmp_path.string() + "': " + std::strerror(e));
    }
    size_t written = 0;
    while (written < content.size()) {
        ssize_t n = ::write(fd, content.data() + written, content.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            int e = errno;
            ::close(fd);
            fs::remove(tmp_path, ec);
            throw ConfigError("Failed writing temporary configuration file '" + tmp_path.string() + "': " + std::strerror(e));
        }
        written += static_cast<size_t>(n);
    }
    if (::fsync(fd) != 0) {
        if (errno != EINVAL && errno != EROFS && errno != ENOTSUP) {
            int e = errno;
            ::close(fd);
            fs::remove(tmp_path, ec);
            throw ConfigError("Failed syncing temporary configuration file '" + tmp_path.string() + "': " + std::strerror(e));
        }
    }
    if (::close(fd) != 0) {
        int e = errno;
        fs::remove(tmp_path, ec);
        throw ConfigError("Failed closing temporary configuration file '" + tmp_path.string() + "': " + std::strerror(e));
    }

    std::error_code ren_ec;
    fs::rename(tmp_path, target, ren_ec);
    if (ren_ec) {
        fs::remove(tmp_path, ec);
        throw ConfigError("Cannot replace configuration file '" + file_path + "': " + ren_ec.message());
    }

    fs::path sync_dir = parent.empty() ? fs::path(".") : parent;
    int dir_fd = ::open(sync_dir.c_str(), O_RDONLY
#ifdef O_DIRECTORY
                        | O_DIRECTORY
#endif
                        );
    if (dir_fd >= 0) {
        (void)::fsync(dir_fd);
        ::close(dir_fd);
    }
#endif
}

} // namespace petrelmesh
