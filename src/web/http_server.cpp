#include "web/http_server.hpp"
#include "core/config.hpp"
#include "core/json.hpp"
#include "core/logger.hpp"
#include "engine/node_admin.hpp"
#include "fb/fb_connection.hpp"
#include "fb/fb_metadata.hpp"
#include "schema/capture.hpp"
#include "schema/control_schema.hpp"
#include "schema/permissions.hpp"
#include "schema/schema_audit.hpp"
#include "web/dashboard_html.hpp"
#include "core/messages.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <optional>
#include <sstream>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using socklen_t = int;
#else
#include <arpa/inet.h>
#include <cerrno>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#define INVALID_SOCKET (-1)
#define SOCKET_ERROR (-1)
#endif

namespace petrelmesh {

namespace {

#ifdef _WIN32
struct WsaInit {
    WsaInit() {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
    }
    ~WsaInit() {
        WSACleanup();
    }
};
void ensure_wsa() {
    static WsaInit inst;
}
void close_socket(intptr_t s) {
    if (s != -1) closesocket(static_cast<SOCKET>(s));
}
void shutdown_and_close_socket(intptr_t s) {
    if (s != -1) {
        shutdown(static_cast<SOCKET>(s), SD_BOTH);
        closesocket(static_cast<SOCKET>(s));
    }
}
void set_socket_timeouts(intptr_t s, int timeout_ms) {
    DWORD tv = static_cast<DWORD>(timeout_ms);
    setsockopt(static_cast<SOCKET>(s), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
    setsockopt(static_cast<SOCKET>(s), SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
}
#else
void ensure_wsa() {}
void close_socket(intptr_t s) {
    if (s != -1) close(static_cast<int>(s));
}
void shutdown_and_close_socket(intptr_t s) {
    if (s != -1) {
        shutdown(static_cast<int>(s), SHUT_RDWR);
        close(static_cast<int>(s));
    }
}
void set_socket_timeouts(intptr_t s, int timeout_ms) {
    struct timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    setsockopt(static_cast<int>(s), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(static_cast<int>(s), SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
    int nosig = 1;
    setsockopt(static_cast<int>(s), SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
#endif
}
#endif

bool send_all(intptr_t sock, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
#ifdef _WIN32
        int n = send(static_cast<SOCKET>(sock), data + sent, static_cast<int>(len - sent), 0);
#else
#ifdef MSG_NOSIGNAL
        const int flags = MSG_NOSIGNAL;
#else
        const int flags = 0;
#endif
        ssize_t n = send(static_cast<int>(sock), data + sent, len - sent, flags);
        if (n < 0 && errno == EINTR) continue;
#endif
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool constant_time_eq(const std::string& a, const std::string& b) {
    const size_t max_len = std::max(a.size(), b.size());
    unsigned char diff = static_cast<unsigned char>(a.size() ^ b.size());
    for (size_t i = 0; i < max_len; ++i) {
        unsigned char ca = (i < a.size()) ? static_cast<unsigned char>(a[i]) : 0;
        unsigned char cb = (i < b.size()) ? static_cast<unsigned char>(b[i]) : 0;
        diff |= static_cast<unsigned char>(ca ^ cb);
    }
    return diff == 0;
}

std::string url_decode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() &&
            std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            unsigned int v = 0;
            std::sscanf(s.substr(i + 1, 2).c_str(), "%x", &v);
            out.push_back(static_cast<char>(v));
            i += 2;
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

std::vector<std::string> split_path(const std::string& path) {
    std::vector<std::string> parts;
    size_t i = 0;
    while (i < path.size()) {
        while (i < path.size() && path[i] == '/') ++i;
        if (i >= path.size()) break;
        size_t j = path.find('/', i);
        if (j == std::string::npos) j = path.size();
        parts.push_back(url_decode(path.substr(i, j - i)));
        i = j;
    }
    return parts;
}

std::string normalize_http_path(const std::string& raw, bool& out_invalid) {
    out_invalid = false;
    std::string out;
    out.reserve(raw.size() + 1);
    size_t i = 0;
    while (i < raw.size()) {
        while (i < raw.size() && raw[i] == '/') ++i;
        if (i >= raw.size()) break;
        size_t j = raw.find('/', i);
        if (j == std::string::npos) j = raw.size();
        std::string raw_seg = raw.substr(i, j - i);
        std::string dec_seg = url_decode(raw_seg);
        if (raw_seg == "." || raw_seg == ".." || dec_seg == "." || dec_seg == ".." ||
            dec_seg.find('\0') != std::string::npos) {
            out_invalid = true;
            return "";
        }
        out.push_back('/');
        out += raw_seg;
        i = j;
    }
    if (out.empty()) out = "/";
    return out;
}

std::string lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim_ascii(const std::string& s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return s.substr(b, e - b);
}

bool split_host_header(const std::string& raw, std::string& out_host, std::string& out_port) {
    out_host.clear();
    out_port.clear();
    std::string s = lower_ascii(trim_ascii(raw));
    if (s.empty()) return false;
    if (s.front() == '[') {
        auto close = s.find(']');
        if (close == std::string::npos) return false;
        out_host = s.substr(1, close - 1);
        if (close + 1 < s.size()) {
            if (s[close + 1] != ':') return false;
            out_port = s.substr(close + 2);
        }
    } else {
        auto col = s.find(':');
        if (col != std::string::npos) {
            if (s.find(':', col + 1) != std::string::npos) return false;
            out_host = s.substr(0, col);
            out_port = s.substr(col + 1);
        } else {
            out_host = s;
        }
    }
    if (out_host.empty()) return false;
    for (unsigned char c : out_port) {
        if (!std::isdigit(c)) return false;
    }
    return true;
}

bool is_allowed_host_header(const std::string& host_hdr, const std::string& bind_host, int actual_port) {
    std::string h, p;
    if (!split_host_header(host_hdr, h, p)) return false;
    std::string bh = lower_ascii(trim_ascii(bind_host));
    bool bind_loopback = (bh.empty() || bh == "127.0.0.1" || bh == "localhost" || bh == "::1");
    bool host_loopback = (h == "127.0.0.1" || h == "localhost" || h == "::1");
    if (bind_loopback) {
        if (!host_loopback) return false;
        if (!p.empty() && actual_port > 0 && p != std::to_string(actual_port)) return false;
        return true;
    }
    if (bh != "0.0.0.0" && bh != "::") {
        if (!host_loopback && h != bh) return false;
    }
    return true;
}

std::string extract_url_origin(const std::string& url) {
    std::string s = lower_ascii(trim_ascii(url));
    size_t scheme_len = 0;
    if (s.rfind("http://", 0) == 0) scheme_len = 7;
    else if (s.rfind("https://", 0) == 0) scheme_len = 8;
    else return "";
    size_t end = s.find_first_of("/?#", scheme_len);
    return (end == std::string::npos) ? s : s.substr(0, end);
}

void shutdown_socket_only(intptr_t s) {
    if (s == -1) return;
#ifdef _WIN32
    shutdown(static_cast<SOCKET>(s), SD_BOTH);
#else
    shutdown(static_cast<int>(s), SHUT_RDWR);
#endif
}

std::string http_status_text(int code) {
    switch (code) {
        case 200: return "200 OK";
        case 400: return "400 Bad Request";
        case 401: return "401 Unauthorized";
        case 403: return "403 Forbidden";
        case 404: return "404 Not Found";
        case 405: return "405 Method Not Allowed";
        case 413: return "413 Payload Too Large";
        case 503: return "503 Service Unavailable";
        default:  return "500 Internal Server Error";
    }
}

std::string json_err(const std::string& msg) {
    JsonValue j = JsonValue::object();
    j["ok"] = false;
    j["error"] = localize(msg);
    return j.dump();
}

JsonValue app_config_to_json(const AppConfig& cfg, bool redact_passwords) {
    JsonValue root = JsonValue::object();

    JsonValue gen = JsonValue::object();
    gen["instance_name"] = cfg.general.instance_name;
    gen["gc_interval_sec"] = cfg.general.gc_interval_sec;
    gen["retention_days"] = cfg.general.retention_days;
    gen["max_offline_days"] = cfg.general.max_offline_days;
    gen["clock_warn_sec"] = cfg.general.clock_warn_sec;
    gen["clock_max_sec"] = cfg.general.clock_max_sec;
    gen["use_events"] = cfg.general.use_events;
    gen["fbclient_path"] = cfg.general.fbclient_path;
    root["general"] = std::move(gen);

    JsonValue web = JsonValue::object();
    web["enabled"] = cfg.web.enabled;
    web["host"] = cfg.web.host;
    web["port"] = cfg.web.port;
    web["public_url"] = cfg.web.public_url;
    web["has_auth_token"] = !cfg.web.auth_token.empty();
    web["language"] = cfg.web.language.empty() ? std::string("auto") : cfg.web.language;
    root["web"] = std::move(web);

    JsonValue log = JsonValue::object();
    log["level"] = cfg.logging.level;
    log["dir"] = cfg.logging.dir;
    log["max_file_mb"] = cfg.logging.max_file_mb;
    log["max_files"] = cfg.logging.max_files;
    root["logging"] = std::move(log);

    JsonValue nodes = JsonValue::array();
    for (const auto& n : cfg.nodes) {
        JsonValue jn = JsonValue::object();
        jn["id"] = n.id;
        jn["database"] = n.database;
        jn["user"] = n.user;
        jn["has_password"] = !n.password.empty();
        if (!redact_passwords) jn["password"] = n.password;
        jn["sysdba_user"] = n.sysdba_user;
        jn["has_sysdba_password"] = !n.sysdba_password.empty();
        if (!redact_passwords) jn["sysdba_password"] = n.sysdba_password;
        jn["charset"] = n.charset;
        jn["wire_crypt"] = n.wire_crypt;
        jn["auth_client"] = n.auth_client;
        jn["fbclient_path"] = n.fbclient_path;
        nodes.push_back(std::move(jn));
    }
    root["nodes"] = std::move(nodes);

    JsonValue links = JsonValue::array();
    for (const auto& l : cfg.links) {
        JsonValue jl = JsonValue::object();
        jl["id"] = l.id;
        jl["description"] = l.description;
        jl["source"] = l.source;
        jl["target"] = l.target;
        jl["enabled"] = l.enabled;
        jl["poll_interval_ms"] = l.poll_interval_ms;
        jl["batch_size"] = l.batch_size;
        jl["conflict"] = to_string(l.conflict);
        jl["initial_sync"] = to_string(l.initial_sync);
        jl["fk_max_depth"] = l.fk_max_depth;
        jl["use_batch_api"] = l.use_batch_api;

        JsonValue excl = JsonValue::array();
        for (const auto& e : l.exclude_tables) excl.push_back(e);
        jl["exclude_tables"] = std::move(excl);

        JsonValue tbls = JsonValue::array();
        for (const auto& t : l.tables) {
            JsonValue jt = JsonValue::object();
            jt["source_table"] = t.source_table;
            jt["target_table"] = t.target_table;
            JsonValue pks = JsonValue::array();
            for (const auto& p : t.pk_columns) pks.push_back(p);
            jt["pk_columns"] = std::move(pks);
            JsonValue cols = JsonValue::array();
            for (const auto& c : t.columns) cols.push_back(c);
            jt["columns"] = std::move(cols);
            JsonValue cmap = JsonValue::object();
            for (const auto& [k, v] : t.column_map) cmap[k] = v;
            jt["column_map"] = std::move(cmap);
            if (t.conflict) jt["conflict"] = to_string(*t.conflict);
            tbls.push_back(std::move(jt));
        }
        jl["tables"] = std::move(tbls);
        links.push_back(std::move(jl));
    }
    root["links"] = std::move(links);
    return root;
}

NodeConfig node_from_json(const JsonValue& jn, const NodeConfig* existing) {
    NodeConfig n;
    if (existing) n = *existing;
    if (auto* v = jn.find("id"); v && v->is_string()) n.id = v->as_string();
    if (auto* v = jn.find("database"); v && v->is_string()) n.database = v->as_string();
    if (auto* v = jn.find("user"); v && v->is_string()) n.user = v->as_string();
    if (auto* v = jn.find("password"); v && v->is_string() && !v->as_string().empty()) {
        n.password = v->as_string();
    }
    if (auto* v = jn.find("sysdba_user"); v && v->is_string()) n.sysdba_user = v->as_string();
    if (auto* v = jn.find("sysdba_password"); v && v->is_string() && !v->as_string().empty()) {
        n.sysdba_password = v->as_string();
    }
    if (auto* v = jn.find("charset"); v && v->is_string()) n.charset = v->as_string();
    if (auto* v = jn.find("wire_crypt"); v && v->is_string()) n.wire_crypt = v->as_string();
    if (auto* v = jn.find("auth_client"); v && v->is_string()) n.auth_client = v->as_string();
    if (auto* v = jn.find("fbclient_path"); v && v->is_string()) n.fbclient_path = v->as_string();
    return n;
}

AppConfig app_config_from_json(const JsonValue& root, const AppConfig& existing) {
    AppConfig cfg;
    cfg.general = existing.general;
    cfg.web = existing.web;
    cfg.logging = existing.logging;

    if (auto* g = root.find("general"); g && g->is_object()) {
        if (auto* v = g->find("instance_name"); v && v->is_string()) cfg.general.instance_name = v->as_string();
        if (auto* v = g->find("gc_interval_sec"); v && v->is_number()) cfg.general.gc_interval_sec = static_cast<int>(v->as_int(300));
        if (auto* v = g->find("retention_days"); v && v->is_number()) cfg.general.retention_days = static_cast<int>(v->as_int(30));
        if (auto* v = g->find("max_offline_days"); v && v->is_number()) cfg.general.max_offline_days = static_cast<int>(v->as_int(30));
        if (auto* v = g->find("clock_warn_sec"); v && v->is_number()) cfg.general.clock_warn_sec = static_cast<int>(v->as_int(2));
        if (auto* v = g->find("clock_max_sec"); v && v->is_number()) cfg.general.clock_max_sec = static_cast<int>(v->as_int(300));
        if (auto* v = g->find("use_events"); v && v->is_bool()) cfg.general.use_events = v->as_bool();
        if (auto* v = g->find("fbclient_path"); v && v->is_string()) cfg.general.fbclient_path = v->as_string();
    }

    if (auto* w = root.find("web"); w && w->is_object()) {
        if (auto* v = w->find("enabled"); v && v->is_bool()) cfg.web.enabled = v->as_bool();
        if (auto* v = w->find("host"); v && v->is_string()) cfg.web.host = v->as_string();
        if (auto* v = w->find("port"); v && v->is_number()) cfg.web.port = static_cast<int>(v->as_int(8090));
        if (auto* v = w->find("public_url"); v && v->is_string()) cfg.web.public_url = v->as_string();
        if (auto* v = w->find("auth_token"); v && v->is_string() && !v->as_string().empty()) {
            cfg.web.auth_token = v->as_string();
        }
        if (auto* v = w->find("language"); v && v->is_string()) {
            std::string lang = v->as_string();
            for (char& c : lang) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            cfg.web.language = lang.empty() ? std::string("auto") : lang;
        }
    }

    if (auto* lg = root.find("logging"); lg && lg->is_object()) {
        if (auto* v = lg->find("level"); v && v->is_string()) cfg.logging.level = v->as_string();
        if (auto* v = lg->find("dir"); v && v->is_string()) cfg.logging.dir = v->as_string();
        if (auto* v = lg->find("max_file_mb"); v && v->is_number()) cfg.logging.max_file_mb = static_cast<int>(v->as_int(20));
        if (auto* v = lg->find("max_files"); v && v->is_number()) cfg.logging.max_files = static_cast<int>(v->as_int(10));
    }

    if (auto* nodes = root.find("nodes"); nodes && nodes->is_array()) {
        for (const auto& jn : nodes->as_array()) {
            if (!jn.is_object()) continue;
            std::string nid;
            std::string orig_id;
            if (auto* v = jn.find("id"); v && v->is_string()) nid = v->as_string();
            if (auto* v = jn.find("original_id"); v && v->is_string()) orig_id = v->as_string();
            const NodeConfig* ex = nullptr;
            if (!orig_id.empty()) ex = existing.find_node(orig_id);
            if (!ex && !nid.empty()) ex = existing.find_node(nid);
            NodeConfig n = node_from_json(jn, ex);
            if (n.id.empty()) throw ConfigError("Every node requires a non-empty 'id'");
            if (n.database.empty()) throw ConfigError(msg("Node '{}' requires a non-empty 'database'", n.id));
            cfg.nodes.push_back(std::move(n));
        }
    } else {
        cfg.nodes = existing.nodes;
    }

    if (auto* links = root.find("links"); links && links->is_array()) {
        for (const auto& jl : links->as_array()) {
            if (!jl.is_object()) continue;
            LinkConfig l;
            if (auto* v = jl.find("id"); v && v->is_string()) l.id = v->as_string();
            if (auto* v = jl.find("description"); v && v->is_string()) l.description = v->as_string();
            if (auto* v = jl.find("source"); v && v->is_string()) l.source = v->as_string();
            if (auto* v = jl.find("target"); v && v->is_string()) l.target = v->as_string();
            if (auto* v = jl.find("enabled"); v && v->is_bool()) l.enabled = v->as_bool();
            if (auto* v = jl.find("poll_interval_ms"); v && v->is_number()) l.poll_interval_ms = static_cast<int>(v->as_int(2000));
            if (auto* v = jl.find("batch_size"); v && v->is_number()) l.batch_size = static_cast<int>(v->as_int(500));
            if (auto* v = jl.find("conflict"); v && v->is_string()) l.conflict = parse_conflict_policy(v->as_string());
            if (auto* v = jl.find("initial_sync"); v && v->is_string()) l.initial_sync = parse_initial_sync(v->as_string());
            if (auto* v = jl.find("fk_max_depth"); v && v->is_number()) l.fk_max_depth = static_cast<int>(v->as_int(5));
            if (auto* v = jl.find("use_batch_api"); v && v->is_bool()) l.use_batch_api = v->as_bool();
            if (auto* excl = jl.find("exclude_tables"); excl && excl->is_array()) {
                for (const auto& e : excl->as_array()) {
                    if (e.is_string() && !e.as_string().empty()) l.exclude_tables.push_back(e.as_string());
                }
            }
            if (auto* tbls = jl.find("tables"); tbls && tbls->is_array()) {
                for (const auto& jt : tbls->as_array()) {
                    if (!jt.is_object()) continue;
                    TableRule tr;
                    if (auto* v = jt.find("source_table"); v && v->is_string()) tr.source_table = v->as_string();
                    if (auto* v = jt.find("target_table"); v && v->is_string()) tr.target_table = v->as_string();
                    if (auto* v = jt.find("pk_columns"); v && v->is_array()) {
                        for (const auto& p : v->as_array()) if (p.is_string()) tr.pk_columns.push_back(p.as_string());
                    }
                    if (auto* v = jt.find("columns"); v && v->is_array()) {
                        for (const auto& c : v->as_array()) if (c.is_string()) tr.columns.push_back(c.as_string());
                    }
                    if (auto* v = jt.find("column_map"); v && v->is_object()) {
                        for (const auto& [k, val] : v->as_object()) {
                            if (val.is_string()) tr.column_map[k] = val.as_string();
                        }
                    }
                    if (auto* v = jt.find("conflict"); v && v->is_string() && !v->as_string().empty()) {
                        tr.conflict = parse_conflict_policy(v->as_string());
                    }
                    if (!tr.source_table.empty()) l.tables.push_back(std::move(tr));
                }
            }

            if (l.id.empty()) throw ConfigError("Every link requires a non-empty 'id'");
            if (!cfg.find_node(l.source)) throw ConfigError(msg("Link '{}' references unknown source '{}'", l.id, l.source));
            if (!cfg.find_node(l.target)) throw ConfigError(msg("Link '{}' references unknown target '{}'", l.id, l.target));
            cfg.links.push_back(std::move(l));
        }
    } else {
        cfg.links = existing.links;
    }

    validate_config(cfg);
    return cfg;
}

} // namespace

HttpServer::HttpServer(Coordinator& coordinator, const WebConfig& cfg)
    : coordinator_(coordinator), cfg_(cfg)
{
    ensure_wsa();
}

HttpServer::~HttpServer() {
    stop();
}

void HttpServer::start() {
    if (!cfg_.enabled || running_.load()) return;

    if (!cfg_.auth_token.empty() && resolve_secret_value(cfg_.auth_token).empty()) {
        throw std::runtime_error(
            "Configured web.auth_token resolved to an empty secret; refusing to start HTTP server without authentication");
    }
    // Enforced here too: callers may override the host after validate_config (e.g. `ui --host`).
    if (cfg_.auth_token.empty() && !is_loopback_host(cfg_.host)) {
        throw std::runtime_error(msg("web.auth_token is required when web.host ('{}') is non-loopback; refusing to start HTTP server "
                                     "without authentication",
                                     cfg_.host));
    }

#ifdef _WIN32
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        throw std::runtime_error("Failed to create HTTP listen socket");
    }
#else
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        throw std::runtime_error("Failed to create HTTP listen socket");
    }
#endif

    int opt = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(cfg_.port));
    if (cfg_.host.empty() || cfg_.host == "0.0.0.0") {
        addr.sin_addr.s_addr = INADDR_ANY;
    } else {
        if (inet_pton(AF_INET, cfg_.host.c_str(), &addr.sin_addr) != 1) {
            close_socket(static_cast<intptr_t>(s));
            throw std::runtime_error(msg("Invalid web.host IPv4 address: {}", cfg_.host));
        }
    }

    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        close_socket(static_cast<intptr_t>(s));
        throw std::runtime_error(msg("Failed to bind HTTP server on {}:{}", cfg_.host, cfg_.port));
    }

    if (listen(s, 32) == SOCKET_ERROR) {
        close_socket(static_cast<intptr_t>(s));
        throw std::runtime_error("Failed to listen on HTTP socket");
    }

    sockaddr_in bound{};
    socklen_t blen = sizeof(bound);
    if (getsockname(s, reinterpret_cast<sockaddr*>(&bound), &blen) == 0) {
        actual_port_.store(ntohs(bound.sin_port));
    } else {
        actual_port_.store(cfg_.port);
    }

    listen_sock_.store(static_cast<intptr_t>(s), std::memory_order_release);
    running_.store(true);
    Logger::instance().info("Web", "Dashboard listening on http://" + cfg_.host + ":" + std::to_string(actual_port_.load()));
    thread_ = std::jthread([this](std::stop_token st) { accept_loop(st); });
}

struct HttpServer::ClientSlot {
    std::mutex sock_mu;
    intptr_t sock = -1;
    std::atomic<bool> done{false};
    std::jthread thread;
};

void HttpServer::reap_finished_clients() {
    std::vector<std::unique_ptr<ClientSlot>> finished;
    {
        std::lock_guard<std::mutex> lk(clients_mu_);
        for (auto it = clients_.begin(); it != clients_.end();) {
            if ((*it)->done.load()) {
                finished.push_back(std::move(*it));
                it = clients_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& slot : finished) {
        if (slot->thread.joinable()) slot->thread.join();
    }
}

void HttpServer::stop() {
    if (!running_.exchange(false)) return;
    if (thread_.joinable()) thread_.request_stop();
    intptr_t sock = listen_sock_.exchange(-1, std::memory_order_acq_rel);
    if (sock != -1) {
#ifdef _WIN32
        shutdown_and_close_socket(sock);
#else
        shutdown_socket_only(sock);
#endif
    }
    if (thread_.joinable()) {
        thread_.join();
    }
#ifndef _WIN32
    if (sock != -1) {
        close_socket(sock);
    }
#endif
    std::vector<std::unique_ptr<ClientSlot>> remaining;
    {
        std::lock_guard<std::mutex> lk(clients_mu_);
        remaining = std::move(clients_);
        clients_.clear();
    }
    for (auto& slot : remaining) {
        std::lock_guard<std::mutex> lk(slot->sock_mu);
        if (slot->sock != -1) {
            shutdown_socket_only(slot->sock);
        }
    }
    for (auto& slot : remaining) {
        if (slot->thread.joinable()) {
            slot->thread.join();
        }
    }
}

void HttpServer::accept_loop(std::stop_token st) {
    while (!st.stop_requested() && running_.load()) {
        reap_finished_clients();
        intptr_t lsock = listen_sock_.load(std::memory_order_acquire);
        if (lsock == -1) break;
#ifdef _WIN32
        SOCKET client = accept(static_cast<SOCKET>(lsock), nullptr, nullptr);
        if (client == INVALID_SOCKET) {
            if (st.stop_requested() || !running_.load()) break;
            continue;
        }
#else
        pollfd pfd{};
        pfd.fd = static_cast<int>(lsock);
        pfd.events = POLLIN;
        int pr = poll(&pfd, 1, 250);
        if (pr == 0) continue;
        if (pr < 0) {
            if (errno == EINTR && !st.stop_requested() && running_.load()) continue;
            break;
        }
        if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) && !(pfd.revents & POLLIN)) {
            break;
        }
        int client = accept(static_cast<int>(lsock), nullptr, nullptr);
        if (client < 0) {
            if (st.stop_requested() || !running_.load()) break;
            continue;
        }
#endif
        intptr_t cs = static_cast<intptr_t>(client);
        if (active_clients_.load() >= 32) {
            const std::string busy_body = R"({"ok":false,"error":"Busy"})";
            std::string busy = "HTTP/1.1 503 Service Unavailable\r\nContent-Type: application/json\r\nContent-Length: " +
                               std::to_string(busy_body.size()) + "\r\nConnection: close\r\n\r\n" + busy_body;
            send_all(cs, busy.data(), busy.size());
            close_socket(cs);
            continue;
        }
        active_clients_.fetch_add(1);
        auto slot = std::make_unique<ClientSlot>();
        slot->sock = cs;
        ClientSlot* raw_slot = slot.get();
        std::lock_guard<std::mutex> lk(clients_mu_);
        slot->thread = std::jthread([this, raw_slot]() {
            struct Guard {
                ClientSlot* slot;
                std::atomic<int>& cnt;
                ~Guard() {
                    {
                        std::lock_guard<std::mutex> s_lk(slot->sock_mu);
                        if (slot->sock != -1) {
                            close_socket(slot->sock);
                            slot->sock = -1;
                        }
                    }
                    slot->done.store(true);
                    cnt.fetch_sub(1);
                }
            } guard{raw_slot, active_clients_};
            intptr_t fd = -1;
            {
                std::lock_guard<std::mutex> s_lk(raw_slot->sock_mu);
                fd = raw_slot->sock;
            }
            if (fd != -1) {
                try {
                    handle_client(fd);
                } catch (const std::exception& ex) {
                    Logger::instance().error("Web", std::string("Unhandled HTTP worker exception: ") + ex.what());
                } catch (...) {
                    Logger::instance().error("Web", "Unhandled unknown HTTP worker exception");
                }
            }
        });
        clients_.push_back(std::move(slot));
    }
    reap_finished_clients();
}

void HttpServer::handle_client(intptr_t client_sock) {
    set_socket_timeouts(client_sock, 10000);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    std::string raw_req;
    raw_req.reserve(4096);
    char buf[8192];
    size_t hdr_end = std::string::npos;

    while (raw_req.size() < 65536) {
        if (std::chrono::steady_clock::now() > deadline) {
            return;
        }
#ifdef _WIN32
        int n = recv(static_cast<SOCKET>(client_sock), buf, sizeof(buf), 0);
#else
        int n = static_cast<int>(recv(static_cast<int>(client_sock), buf, sizeof(buf), 0));
#endif
        if (n <= 0) break;
        raw_req.append(buf, static_cast<size_t>(n));
        hdr_end = raw_req.find("\r\n\r\n");
        if (hdr_end != std::string::npos) break;
    }

    if (raw_req.empty() || hdr_end == std::string::npos) {
        return;
    }

    std::string hdr_block = raw_req.substr(0, hdr_end);
    std::string body = raw_req.substr(hdr_end + 4);

    std::istringstream iss(hdr_block);
    std::string method, raw_target, version;
    iss >> method >> raw_target >> version;

    std::string auth_header;
    std::string host_header;
    std::string origin_header;
    std::string referer_header;
    std::string sec_fetch_site;
    std::string language_header;
    size_t content_len = 0;
    bool seen_cl = false;
    bool seen_host = false;
    bool bad_framing = false;
    std::string line;
    std::getline(iss, line);
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) break;
        auto col = line.find(':');
        if (col != std::string::npos) {
            std::string hname = lower_ascii(trim_ascii(line.substr(0, col)));
            std::string hval = trim_ascii(line.substr(col + 1));
            if (hname == "authorization") {
                auth_header = hval;
            } else if (hname == "host") {
                if (seen_host) bad_framing = true;
                seen_host = true;
                host_header = hval;
            } else if (hname == "origin") {
                origin_header = hval;
            } else if (hname == "referer") {
                referer_header = hval;
            } else if (hname == "sec-fetch-site") {
                sec_fetch_site = hval;
            } else if (hname == "x-petrelmesh-language") {
                language_header = lower_ascii(hval);
            } else if (hname == "transfer-encoding") {
                bad_framing = true;
            } else if (hname == "content-length") {
                if (seen_cl || hval.empty()) {
                    bad_framing = true;
                } else {
                    bool all_digits = true;
                    for (unsigned char c : hval) {
                        if (!std::isdigit(c)) {
                            all_digits = false;
                            break;
                        }
                    }
                    if (!all_digits) {
                        bad_framing = true;
                    } else {
                        try {
                            content_len = static_cast<size_t>(std::stoull(hval));
                        } catch (...) {
                            bad_framing = true;
                        }
                    }
                }
                seen_cl = true;
            }
        }
    }

    // The panel asks for the language of its reader; other programs get the original texts.
    const LanguageScope language(language_header == "es" ? Language::Spanish : Language::English);
    auto send_json_error = [&](int code, const std::string& msg) {
        std::string err = json_err(msg);
        std::ostringstream r;
        r << "HTTP/1.1 " << http_status_text(code) << "\r\nContent-Type: application/json; charset=utf-8\r\nContent-Length: "
          << err.size() << "\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n" << err;
        std::string out = r.str();
        send_all(client_sock, out.data(), out.size());
    };

    if (bad_framing) {
        send_json_error(400, "Malformed Content-Length, Host, or Transfer-Encoding header");
        return;
    }

    constexpr size_t kMaxBodyBytes = 2u * 1024u * 1024u;
    if (content_len > kMaxBodyBytes) {
        send_json_error(413, "Payload too large");
        return;
    }

    std::string m_up = method;
    for (char& c : m_up) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    const bool state_changing = (m_up == "POST" || m_up == "PUT" || m_up == "DELETE" || m_up == "PATCH");

    // With a proxy in front, the one the browser sees. The proxy may or may not pass its own Host on.
    const std::string public_origin = extract_url_origin(cfg_.public_url);
    if (host_header.empty()) {
        if (lower_ascii(version) == "http/1.1" || state_changing) {
            send_json_error(400, "Missing Host header");
            return;
        }
    } else if (!is_allowed_host_header(host_header, cfg_.host, actual_port_.load()) &&
               (public_origin.empty() || public_origin.substr(public_origin.find("://") + 3) != lower_ascii(trim_ascii(host_header)))) {
        send_json_error(403, "Invalid Host header");
        return;
    }

    while (body.size() < content_len) {
        if (std::chrono::steady_clock::now() > deadline) {
            return;
        }
#ifdef _WIN32
        int n = recv(static_cast<SOCKET>(client_sock), buf, sizeof(buf), 0);
#else
        int n = static_cast<int>(recv(static_cast<int>(client_sock), buf, sizeof(buf), 0));
#endif
        if (n <= 0) break;
        body.append(buf, static_cast<size_t>(n));
    }
    if (body.size() > content_len) {
        body.resize(content_len);
    }

    auto qpos = raw_target.find('?');
    std::string path = (qpos == std::string::npos) ? raw_target : raw_target.substr(0, qpos);

    int status = 200;
    std::string ctype = "application/json; charset=utf-8";
    std::string resp_body;

    // Cross-origin CSRF guard on state-changing requests (Sec-Fetch-Site + Origin + Referer)
    if (state_changing) {
        std::string host_low = lower_ascii(trim_ascii(host_header));
        std::string sfs = lower_ascii(sec_fetch_site);
        if (!sfs.empty() && sfs != "same-origin" && sfs != "same-site" && sfs != "none") {
            status = 403;
            resp_body = json_err("Cross-site request blocked");
        } else if (!origin_header.empty()) {
            std::string orig_low = lower_ascii(trim_ascii(origin_header));
            bool same_origin = !host_low.empty() &&
                               (orig_low == "http://" + host_low || orig_low == "https://" + host_low);
            if (!same_origin && (public_origin.empty() || orig_low != public_origin)) {
                status = 403;
                resp_body = json_err("Cross-origin request blocked");
            }
        } else if (!referer_header.empty()) {
            std::string ref_orig = extract_url_origin(referer_header);
            bool same_origin = !host_low.empty() &&
                               (ref_orig == "http://" + host_low || ref_orig == "https://" + host_low);
            if (!same_origin && (public_origin.empty() || ref_orig != public_origin)) {
                status = 403;
                resp_body = json_err("Cross-origin referer blocked");
            }
        }
    }

    if (resp_body.empty()) {
        resp_body = route_request(m_up, path, body, auth_header, status, ctype);
    }

    std::ostringstream resp;
    resp << "HTTP/1.1 " << http_status_text(status) << "\r\n"
         << "Content-Type: " << ctype << "\r\n"
         << "Content-Length: " << resp_body.size() << "\r\n"
         << "Cache-Control: no-store\r\n"
         << "X-Content-Type-Options: nosniff\r\n"
         << "X-Frame-Options: DENY\r\n"
         << "Referrer-Policy: no-referrer\r\n";
    if (ctype.find("text/html") != std::string::npos) {
        resp << "Content-Security-Policy: default-src 'self'; "
                "script-src 'self' 'unsafe-inline'; "
                "style-src 'self' 'unsafe-inline'; "
                "img-src 'self' data:; "
                "connect-src 'self'; "
                "frame-ancestors 'none'\r\n";
    }
    resp << "Connection: close\r\n\r\n";
    std::string hdr = resp.str();

    if (send_all(client_sock, hdr.data(), hdr.size()) && !resp_body.empty()) {
        send_all(client_sock, resp_body.data(), resp_body.size());
    }
}

std::string HttpServer::route_request(const std::string& method,
                                      const std::string& path,
                                      const std::string& req_body,
                                      const std::string& auth_header,
                                      int& out_status,
                                      std::string& out_content_type)
{
    bool bad_path = false;
    std::string norm_path = normalize_http_path(path, bad_path);
    if (bad_path) {
        out_status = 400;
        return json_err("Invalid request path");
    }
    auto parts = split_path(norm_path);

    if (method == "GET" && (norm_path == "/" || norm_path == "/index.html")) {
        out_status = 200;
        out_content_type = "text/html; charset=utf-8";
        return DASHBOARD_HTML;
    }

    bool is_health = (method == "GET" && parts.size() == 2 && parts[0] == "api" && parts[1] == "health");
    if (is_health) {
        out_status = 200;
        JsonValue j = JsonValue::object();
        j["status"] = "ok";
        j["instance"] = coordinator_.config_copy().general.instance_name;
        j["running"] = coordinator_.is_running();
        return j.dump();
    }

    const std::string resolved_token = resolve_secret_value(cfg_.auth_token);
    if (!cfg_.auth_token.empty() && !parts.empty() && parts[0] == "api") {
        if (resolved_token.empty()) {
            out_status = 503;
            return json_err("Authentication misconfigured: web.auth_token resolved to empty");
        }
        std::string expected = "Bearer " + resolved_token;
        if (!constant_time_eq(auth_header, expected)) {
            out_status = 401;
            JsonValue j = JsonValue::object();
            j["error"] = localize("Unauthorized");
            return j.dump();
        }
    }

    if (method == "GET" && norm_path == "/api/status") {
        out_status = 200;
        auto cfg_snap = coordinator_.config_copy();
        JsonValue j = JsonValue::object();
        j["instance"] = cfg_snap.general.instance_name;
        j["running"] = coordinator_.is_running();
        JsonValue arr = JsonValue::array();
        for (const auto& s : coordinator_.links()) {
            JsonValue item = JsonValue::object();
            item["id"] = s.id;
            item["description"] = s.description;
            item["source"] = s.source;
            item["target"] = s.target;
            item["state"] = to_string(s.state);
            item["note"] = localize(s.note);
            item["source_engine"] = s.source_engine;
            item["target_engine"] = s.target_engine;
            item["sealed"] = s.sealed;
            item["cursor"] = s.cursor;
            item["pending"] = s.pending;
            item["owed"] = s.owed;
            item["owed_with_error"] = s.owed_with_error;
            item["open_conflicts"] = s.open_conflicts;
            item["applied"] = static_cast<int64_t>(s.applied);
            item["known"] = static_cast<int64_t>(s.known);
            item["conflicts"] = static_cast<int64_t>(s.conflicts);
            item["parents"] = static_cast<int64_t>(s.parents);
            item["batches"] = static_cast<int64_t>(s.batches);
            item["reconnects"] = static_cast<int64_t>(s.reconnects);
            item["last_batch_ms"] = s.last_batch_ms;
            item["last_sync_utc"] = s.last_sync_utc;
            item["last_error"] = localize(s.last_error);
            arr.push_back(std::move(item));
        }
        j["links"] = std::move(arr);
        JsonValue nodes = JsonValue::array();
        for (const auto& s : coordinator_.nodes()) {
            JsonValue item = JsonValue::object();
            item["id"] = s.id;
            item["engine"] = s.engine;
            item["connected"] = s.connected;
            item["events"] = s.events;
            item["clock_error_ms"] = s.clock_error_ms;
            item["sealed"] = s.sealed;
            item["last_error"] = localize(s.last_error);
            nodes.push_back(std::move(item));
        }
        j["nodes"] = std::move(nodes);
        const AppConfig cfg = coordinator_.config_copy();
        JsonValue limits = JsonValue::object();
        limits["warn"] = cfg.general.clock_warn_sec;
        limits["max"] = cfg.general.clock_max_sec;
        j["clock_limits"] = std::move(limits);
        return j.dump();
    }

    if (method == "GET" && norm_path == "/api/config") {
        out_status = 200;
        JsonValue j = app_config_to_json(coordinator_.config_copy(), true);
        j["config_path"] = coordinator_.config_path();
        return j.dump();
    }

    if (method == "PUT" && norm_path == "/api/config") {
        try {
            JsonValue body_json = JsonValue::parse(req_body);
            static std::mutex one_at_a_time; // or the file and the engine could end up with different ones
            std::lock_guard<std::mutex> turn(one_at_a_time);
            auto existing = coordinator_.config_copy();
            AppConfig new_cfg = app_config_from_json(body_json, existing);
            bool restart_required =
                (new_cfg.web.enabled != existing.web.enabled ||
                 new_cfg.web.host != existing.web.host ||
                 new_cfg.web.port != existing.web.port ||
                 new_cfg.web.auth_token != existing.web.auth_token ||
                 new_cfg.web.public_url != existing.web.public_url ||
                 new_cfg.logging.dir != existing.logging.dir ||
                 new_cfg.general.fbclient_path != existing.general.fbclient_path);
            std::string cfg_path = coordinator_.config_path();
            if (!cfg_path.empty()) {
                save_config_toml(new_cfg, cfg_path);
            }
            bool reload = true;
            if (auto* v = body_json.find("reload"); v && v->is_bool()) reload = v->as_bool();
            if (reload) {
                coordinator_.reload(new_cfg);
            }
            out_status = 200;
            JsonValue res = JsonValue::object();
            res["ok"] = true;
            res["config_path"] = cfg_path;
            res["nodes"] = static_cast<int64_t>(new_cfg.nodes.size());
            res["links"] = static_cast<int64_t>(new_cfg.links.size());
            res["restart_required"] = restart_required;
            return res.dump();
        } catch (const std::exception& ex) {
            out_status = 400;
            return json_err(ex.what());
        }
    }

    if (method == "GET" && norm_path == "/api/logs") {
        out_status = 200;
        JsonValue j = JsonValue::object();
        JsonValue arr = JsonValue::array();
        for (const auto& line : Logger::instance().recent_lines(200)) {
            arr.push_back(line);
        }
        j["lines"] = std::move(arr);
        return j.dump();
    }

    if (method == "GET" && norm_path == "/api/owed") {
        out_status = 200;
        JsonValue j = JsonValue::object();
        JsonValue arr = JsonValue::array();
        for (const auto& o : coordinator_.owed()) {
            JsonValue row = JsonValue::object();
            row["node"] = o.node;
            row["link"] = o.link;
            row["table"] = o.table;
            row["table_number"] = o.table_number;
            row["key"] = o.key;
            row["key_hex"] = o.key_hex;
            row["attempts"] = o.attempts;
            row["error"] = localize(o.error);
            row["since_ms"] = o.since_ms;
            row["next_ms"] = o.next_ms;
            arr.push_back(std::move(row));
        }
        j["items"] = std::move(arr);
        return j.dump();
    }

    if (method == "POST" && norm_path == "/api/owed/retry") {
        try {
            const JsonValue body = JsonValue::parse(req_body);
            auto text = [&](const char* name) { const auto* v = body.find(name); return v && v->is_string() ? v->as_string() : std::string(); };
            const auto* number = body.find("table_number");
            JsonValue j = JsonValue::object();
            j["ok"] = true;
            j["rows"] = coordinator_.retry_owed(text("node"), text("link"), number && number->is_number() ? static_cast<int>(number->as_int(0)) : 0, text("key_hex"));
            out_status = 200;
            return j.dump();
        } catch (const std::exception& ex) {
            out_status = 400;
            return json_err(ex.what());
        }
    }

    if (method == "POST" && norm_path == "/api/owed/retry-all") {
        JsonValue j = JsonValue::object();
        int64_t rows = 0;
        std::string error;
        for (const auto& n : coordinator_.config_copy().nodes) { // also while the engine is stopped
            try {
                rows += coordinator_.retry_owed(n.id, "", 0, "");
            } catch (const std::exception& ex) {
                error = n.id + ": " + localize(ex.what()); // the others still get their turn
            }
        }
        j["ok"] = error.empty();
        j["rows"] = rows;
        if (!error.empty()) j["error"] = error;
        out_status = 200;
        return j.dump();
    }

    if (method == "GET" && norm_path == "/api/conflicts") {
        out_status = 200;
        JsonValue j = JsonValue::object();
        JsonValue arr = JsonValue::array();
        for (const auto& c : coordinator_.conflicts(false, 100)) {
            JsonValue row = JsonValue::object();
            row["node"] = c.node;
            row["id"] = c.id;
            row["link"] = c.link;
            row["table"] = c.table;
            row["key"] = c.key;
            row["winner"] = c.winner;
            row["won_ms"] = c.won_ms;
            row["lost_ms"] = c.lost_ms;
            row["lost_row"] = c.lost_row;
            row["status"] = std::string(1, c.status);
            row["at_ms"] = c.at_ms;
            arr.push_back(std::move(row));
        }
        j["items"] = std::move(arr);
        return j.dump();
    }

    // /api/conflicts/{node}/{id}/{resolve|restore}
    if (method == "POST" && parts.size() == 5 && parts[0] == "api" && parts[1] == "conflicts") {
        try {
            const int64_t id = std::stoll(parts[3]);
            bool ok = true;
            if (parts[4] == "resolve") ok = coordinator_.resolve_conflict(parts[2], id);
            else if (parts[4] == "restore") coordinator_.restore_conflict(parts[2], id);
            else throw std::runtime_error("Unknown conflict action");
            out_status = ok ? 200 : 404;
            JsonValue j = JsonValue::object();
            j["ok"] = ok;
            return j.dump();
        } catch (const std::exception& ex) {
            out_status = 400;
            return json_err(ex.what());
        }
    }

    if (method == "POST" && norm_path == "/api/purge") {
        out_status = 200;
        JsonValue j = JsonValue::object();
        j["purged"] = coordinator_.purge();
        return j.dump();
    }

    // Node endpoints: /api/nodes/{id}/{action}
    if (parts.size() == 4 && parts[0] == "api" && parts[1] == "nodes") {
        const std::string& node_id = parts[2];
        const std::string& act = parts[3];
        auto cfg_snap = coordinator_.config_copy();
        const NodeConfig* stored = cfg_snap.find_node(node_id);

        NodeConfig node_eff;
        if (stored) {
            node_eff = *stored;
        }
        if (method == "POST" && act == "test") {
            if (!req_body.empty()) {
                try {
                    JsonValue bj = JsonValue::parse(req_body);
                    if (auto* jn = bj.find("node"); jn && jn->is_object()) {
                        node_eff = node_from_json(*jn, stored);
                        if (node_eff.id.empty()) node_eff.id = node_id;
                        if (stored) {
                            auto* jpwd = jn->find("password");
                            bool has_pwd = (jpwd && jpwd->is_string() && !jpwd->as_string().empty());
                            auto* jspwd = jn->find("sysdba_password");
                            bool has_spwd = (jspwd && jspwd->is_string() && !jspwd->as_string().empty());
                            bool target_changed = (node_eff.database != stored->database);
                            if ((target_changed || node_eff.user != stored->user) && !has_pwd) {
                                node_eff.password.clear();
                            }
                            if ((target_changed || node_eff.sysdba_user != stored->sysdba_user) && !has_spwd) {
                                node_eff.sysdba_password.clear();
                            }
                        }
                    }
                } catch (...) {}
            }
            if (node_eff.database.empty()) {
                out_status = 404;
                return json_err(msg("Unknown node or missing database: {}", node_id));
            }
        } else {
            if (!stored) {
                out_status = 404;
                return json_err(msg("Node '{}' must be saved in configuration before running '{}'", node_id, act));
            }
            if (node_eff.database.empty()) {
                out_status = 404;
                return json_err(msg("Unknown node or missing database: {}", node_id));
            }
        }

        auto problems_json = [](const std::vector<CapturedTable>& tables) {
            JsonValue arr = JsonValue::array();
            for (const auto& t : tables) {
                if (t.problem.empty()) continue;
                JsonValue j = JsonValue::object();
                j["table"] = t.name;
                j["problem"] = localize(t.problem);
                arr.push_back(std::move(j));
            }
            return arr;
        };
        // Empty when nothing is missing.
        auto permissions_json = [&](const PermissionReport& rep) {
            JsonValue arr = JsonValue::array();
            if (rep.ok()) return arr;
            JsonValue j = JsonValue::object(), tables = JsonValue::array(), grants = JsonValue::array();
            for (const auto& t : rep.tables) tables.push_back(t);
            for (const auto& g : rep.grants) grants.push_back(g);
            j["node"] = node_eff.id;
            j["user"] = rep.user;
            j["error"] = localize(rep.error);
            j["tables"] = std::move(tables);
            j["grants"] = std::move(grants);
            arr.push_back(std::move(j));
            return arr;
        };

        try {
            if (method == "POST" && act == "test") {
                bool use_sysdba = !node_eff.sysdba_password.empty() && node_eff.password.empty();
                FbConnection conn;
                conn.connect(node_eff, use_sysdba);
                const auto schema = FbMetadataReader::read_all_tables_meta(conn);
                out_status = 200;
                JsonValue res = JsonValue::object();
                res["ok"] = true;
                res["engine_version"] = conn.engine_version_str();
                res["tables_count"] = static_cast<int64_t>(schema.size());
                res["prepared"] = ControlSchema::is_installed(conn);
                res["table_problems"] = problems_json(Capture::tables_of(cfg_snap, node_eff.id, schema, ControlSchema::max_key_bytes(conn)));
                res["permission_problems"] = permissions_json(check_permissions(cfg_snap, node_eff));
                return res.dump();
            }

            if (method == "GET" && act == "schema") {
                FbConnection conn;
                conn.connect(node_eff, node_eff.password.empty() && !node_eff.sysdba_password.empty());
                auto all_meta = FbMetadataReader::read_all_tables_meta(conn);
                JsonValue tbls = JsonValue::array();
                for (const auto& [tname, tm] : all_meta) {
                    JsonValue jt = JsonValue::object();
                    jt["name"] = tm.name;
                    JsonValue pks = JsonValue::array();
                    for (const auto& p : tm.pk_columns) pks.push_back(p);
                    jt["pk_columns"] = std::move(pks);

                    JsonValue cols = JsonValue::array();
                    for (const auto& c : tm.columns) {
                        JsonValue jc = JsonValue::object();
                        jc["name"] = c.name;
                        jc["field_type"] = c.field_type;
                        jc["nullable"] = c.nullable;
                        jc["computed"] = c.computed;
                        jc["is_pk"] = c.is_pk;
                        cols.push_back(std::move(jc));
                    }
                    jt["columns"] = std::move(cols);

                    JsonValue fks = JsonValue::array();
                    for (const auto& fk : tm.foreign_keys) {
                        JsonValue jf = JsonValue::object();
                        jf["name"] = fk.constraint_name;
                        jf["ref_table"] = fk.ref_table_name;
                        fks.push_back(std::move(jf));
                    }
                    jt["foreign_keys"] = std::move(fks);
                    tbls.push_back(std::move(jt));
                }
                out_status = 200;
                JsonValue res = JsonValue::object();
                res["ok"] = true;
                res["engine_version"] = conn.engine_version_str();
                res["tables"] = std::move(tbls);
                return res.dump();
            }

            if (method == "POST" && act == "init-db") {
                const NodeSetup setup = prepare_node(cfg_snap, node_eff);
                if (coordinator_.is_running()) coordinator_.reload(cfg_snap); // so that the links learn the tables again
                out_status = 200;
                JsonValue res = JsonValue::object();
                res["ok"] = true;
                res["engine_version"] = setup.engine;
                res["triggers"] = setup.triggers;
                res["table_problems"] = problems_json(setup.problems);
                res["permission_problems"] = permissions_json(setup.permissions);
                JsonValue altering = JsonValue::array();
                for (const auto& a : setup.altering_triggers) {
                    JsonValue j = JsonValue::object(), columns = JsonValue::array();
                    for (const auto& c : a.columns) columns.push_back(c);
                    j["table"] = a.table;
                    j["trigger"] = a.name;
                    j["columns"] = std::move(columns);
                    altering.push_back(std::move(j));
                }
                res["altering_triggers"] = std::move(altering);
                JsonValue open = JsonValue::array();
                for (const auto& c : setup.open_connections) open.push_back(c);
                res["open_connections"] = std::move(open);
                return res.dump();
            }

            if (method == "GET" && act == "audit-triggers") {
                FbConnection conn;
                conn.connect(node_eff, node_eff.password.empty() && !node_eff.sysdba_password.empty());
                auto items = SchemaAudit::audit_business_triggers(conn, node_eff.user);
                JsonValue arr = JsonValue::array();
                for (const auto& it : items) {
                    JsonValue jt = JsonValue::object();
                    jt["table"] = it.trigger.table_name;
                    jt["name"] = it.trigger.name;
                    jt["has_guard"] = it.has_guard;
                    jt["inactive"] = it.trigger.inactive;
                    arr.push_back(std::move(jt));
                }
                out_status = 200;
                JsonValue res = JsonValue::object();
                res["ok"] = true;
                res["triggers"] = std::move(arr);
                return res.dump();
            }

            if (method == "POST" && act == "patch-triggers") {
                FbConnection conn;
                conn.connect(node_eff, !node_eff.sysdba_password.empty());
                auto items = SchemaAudit::audit_business_triggers(conn, node_eff.user);
                int patched = 0;
                JsonValue errs = JsonValue::array();
                for (const auto& it : items) {
                    if (it.has_guard) continue;
                    if (it.patched_ddl.empty()) {
                        errs.push_back(it.trigger.table_name + "." + it.trigger.name + ": " + localize("the guard cannot be added: BEGIN was not found"));
                        continue;
                    }
                    try {
                        conn.execute_immediate(it.patched_ddl);
                        ++patched;
                    } catch (const std::exception& ex) {
                        errs.push_back(it.trigger.table_name + "." + it.trigger.name + ": " + localize(ex.what()));
                    }
                }
                out_status = 200;
                JsonValue res = JsonValue::object();
                res["ok"] = true;
                res["patched"] = patched;
                res["errors"] = std::move(errs);
                return res.dump();
            }

            if (method == "GET" && act == "audit-sequences") {
                FbConnection conn;
                conn.connect(node_eff, node_eff.password.empty() && !node_eff.sysdba_password.empty());
                auto seqs = SchemaAudit::audit_sequences(conn);
                JsonValue arr = JsonValue::array();
                for (const auto& s : seqs) {
                    JsonValue js = JsonValue::object();
                    js["name"] = s.name;
                    js["current_value"] = s.current_value;
                    js["increment"] = s.increment;
                    js["collision_risk"] = s.collision_risk;
                    arr.push_back(std::move(js));
                }
                out_status = 200;
                JsonValue res = JsonValue::object();
                res["ok"] = true;
                res["sequences"] = std::move(arr);
                return res.dump();
            }
        } catch (const std::exception& ex) {
            out_status = 400;
            return json_err(ex.what());
        }
    }

    if (method == "POST" && parts.size() == 4 && parts[0] == "api" && parts[1] == "links") {
        const std::string& id = parts[2];
        const std::string& act = parts[3];
        if (act == "sync") { // reconcile both nodes again
            try {
                std::optional<InitialSync> mode;
                if (!req_body.empty()) {
                    const JsonValue body = JsonValue::parse(req_body);
                    if (auto* v = body.find("mode"); v && v->is_string() && !v->as_string().empty()) mode = parse_initial_sync(v->as_string());
                }
                coordinator_.request_sync(id, mode);
                out_status = 200;
                JsonValue j = JsonValue::object();
                j["ok"] = true;
                return j.dump();
            } catch (const std::exception& ex) {
                out_status = 400;
                return json_err(ex.what());
            }
        }

        bool ok = false;
        if (act == "pause") ok = coordinator_.pause_link(id);
        else if (act == "resume") ok = coordinator_.resume_link(id);
        else if (act == "wake") ok = coordinator_.wake_link(id);
        else {
            out_status = 404;
            return json_err("Unknown link action");
        }
        out_status = ok ? 200 : 404;
        JsonValue j = JsonValue::object();
        j["ok"] = ok;
        return j.dump();
    }

    out_status = 404;
    return json_err("Not found");
}

} // namespace petrelmesh
