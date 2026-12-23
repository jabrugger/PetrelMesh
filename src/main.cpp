#include "core/config.hpp"
#include "core/logger.hpp"
#include "engine/compare.hpp"
#include "engine/coordinator.hpp"
#include "engine/node_admin.hpp"
#include "engine/pair_claim.hpp"
#include "fb/fb_connection.hpp"
#include "fb/fb_library.hpp"
#include "schema/control_schema.hpp"
#include "schema/permissions.hpp"
#include "schema/schema_audit.hpp"
#include "service/win_service.hpp"
#include "web/http_server.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

void print_help() {
    std::cout <<
        "PetrelMesh " PETRELMESH_VERSION " - Replicador logico nativo C++20 para Firebird 3 / 4 / 5\n\n"
        "Uso:\n"
        "  petrelmesh run --config <petrelmesh.toml>\n"
        "  petrelmesh ui [--config <petrelmesh.toml>] [--host 127.0.0.1] [--port 8090]\n"
        "  petrelmesh init-db --config <petrelmesh.toml> [--node <NODE_ID>]\n"
        "  petrelmesh audit-triggers --config <petrelmesh.toml> [--node <NODE_ID>] [--patch]\n"
        "  petrelmesh audit-sequences --config <petrelmesh.toml> [--node <NODE_ID>]\n"
        "  petrelmesh sync --config <petrelmesh.toml> --link <LINK_ID> [--mode replica|merge]\n"
        "  petrelmesh compare --config <petrelmesh.toml> --link <LINK_ID> [--table <TABLE>] [--limit 20] [--max 1000] [--wait 5] [--digest auto|server|client]\n"
        "  petrelmesh status --config <petrelmesh.toml>\n"
        "  petrelmesh owed --config <petrelmesh.toml> [--limit 50] [--retry]\n"
        "  petrelmesh conflicts --config <petrelmesh.toml> [--all] [--limit 50] [--node <NODE_ID> --id <N> --resolve|--restore]\n"
        "  petrelmesh service <install|uninstall|start|stop|run> --config <petrelmesh.toml> [--name petrelmesh]\n"
        "  petrelmesh --version | --help\n";
}

std::string get_opt(const std::vector<std::string>& args, const std::string& flag, const std::string& def = "") {
    for (size_t i = 0; i + 1 < args.size(); ++i) {
        if (args[i] == flag) return args[i + 1];
    }
    return def;
}

bool has_flag(const std::vector<std::string>& args, const std::string& flag) {
    for (const auto& a : args) {
        if (a == flag) return true;
    }
    return false;
}

void init_fb_and_log(const petrelmesh::AppConfig& cfg, bool to_console = true) {
    petrelmesh::Logger::instance().configure(
        petrelmesh::parse_log_level(cfg.logging.level),
        cfg.logging.dir,
        cfg.logging.max_file_mb,
        cfg.logging.max_files,
        to_console);
    if (!cfg.general.fbclient_path.empty()) {
        petrelmesh::FbLibrary::instance().load(cfg.general.fbclient_path);
    } else {
        petrelmesh::FbLibrary::instance().load();
    }
}

void run_engine(const petrelmesh::AppConfig& cfg,
                const std::string& cfg_path,
                std::atomic<bool>& stop_flag,
                bool start_workers = true)
{
    petrelmesh::Coordinator coord(cfg);
    coord.set_config_path(cfg_path);
    std::unique_ptr<petrelmesh::HttpServer> web;
    if (cfg.web.enabled) {
        web = std::make_unique<petrelmesh::HttpServer>(coord, cfg.web);
        web->start();
    }
    if (start_workers) {
        coord.start();
    }
    while (!stop_flag.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    coord.stop();
    if (web) web->stop();
}

std::string readable_time(int64_t ms) {
    if (ms <= 0) return "-";
    const std::time_t t = static_cast<std::time_t>(ms / 1000);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
    return buf;
}

std::string one_line(std::string s) {
    std::replace(s.begin(), s.end(), '\n', ' ');
    return s;
}

void print_missing_permissions(const petrelmesh::NodeConfig& node, const petrelmesh::PermissionReport& rep) {
    if (rep.ok()) return;
    if (!rep.error.empty()) {
        std::cout << "  ATENCION: no se pudieron revisar los permisos de " << rep.user << ", el usuario que replica, en el nodo " << node.id
                  << ":\n    " << rep.error << "\n";
        return;
    }
    std::cout << "  ATENCION: en el nodo " << node.id << " al usuario " << rep.user << " le faltan permisos en " << rep.tables.size()
              << " tabla(s). Los cambios de esas tablas\n"
                 "  quedan pendientes hasta que los tenga. Un administrador de esa base puede darlos con:\n";
    for (const auto& g : rep.grants) std::cout << "    " << g << ";\n";
    std::cout << "  Despues ejecuta este comando otra vez, porque puede faltar algun permiso mas.\n";
}

// Exit code 1 when some node could not be prepared.
int cmd_init_db(const petrelmesh::AppConfig& cfg, const std::string& node_filter) {
    init_fb_and_log(cfg, false);
    int rc = 0;
    for (const auto& node : cfg.nodes) {
        if (!node_filter.empty() && node.id != node_filter) continue;
        std::cout << "Preparando el nodo " << node.id << " (" << node.database << ")...\n";
        try {
            const auto r = petrelmesh::prepare_node(cfg, node);
            std::cout << "  Firebird " << r.engine << ". Tablas que se replican: " << r.triggers << ".\n";
            if (!r.problems.empty()) {
                std::cout << "  ATENCION: " << r.problems.size() << " tabla(s) NO se replican:\n";
                for (const auto& p : r.problems) std::cout << "    - " << p.name << ": " << p.problem << "\n";
                std::cout << "  Una tabla necesita una clave primaria, o que se indiquen sus columnas unicas en pk_columns.\n"
                             "  Si no hace falta replicarla, ponela en exclude_tables y este aviso desaparece.\n";
            }
            print_missing_permissions(node, r.permissions);
            if (!r.altering_triggers.empty()) {
                std::cout << "  ATENCION: " << r.altering_triggers.size() << " trigger(s) modifican la fila que se escribe. Si tambien lo hacen con las que llegan de otro\n"
                             "  nodo, los nodos quedan distintos sin que nadie lo note:\n";
                for (const auto& t : r.altering_triggers) {
                    std::cout << "    - " << t.name << " (tabla " << t.table << ")";
                    for (size_t i = 0; i < t.columns.size(); ++i) std::cout << (i ? ", " : ": cambia ") << t.columns[i];
                    std::cout << (t.columns.empty() ? ": hace UPDATE sobre su propia tabla" : "") << "\n";
                }
                std::cout << "  Para que no actuen sobre lo que escribe PetrelMesh, su cuerpo tiene que empezar con:\n"
                             "    IF (RDB$GET_CONTEXT('USER_SESSION', 'PETRELMESH_ACTIVE') = '1') THEN EXIT;\n"
                             "  audit-triggers --patch lo agrega a todos los triggers de la aplicacion; revisalos antes con audit-triggers.\n";
            }
            if (!r.open_connections.empty()) {
                std::cout << "  ATENCION: la captura cambio mientras habia " << r.open_connections.size() << " conexion(es) abiertas. Lo que esos programas\n"
                             "  escriban con sentencias que ya tenian preparadas NO se replica hasta que se conecten de nuevo.\n"
                             "  Reinicialos antes de poner en marcha los enlaces:\n";
                std::map<std::string, int> times;
                for (const auto& c : r.open_connections) ++times[c];
                for (const auto& [who, n] : times) std::cout << "    - " << who << (n > 1 ? " x" + std::to_string(n) : "") << "\n";
            }
        } catch (const std::exception& ex) {
            rc = 1;
            std::cerr << "  ERROR: " << ex.what() << "\n";
        }
    }
    return rc;
}

int cmd_audit_triggers(const petrelmesh::AppConfig& cfg, const std::string& node_filter, bool do_patch) {
    init_fb_and_log(cfg, true);
    int unguarded_total = 0;
    int patch_failures = 0;
    for (const auto& node : cfg.nodes) {
        if (!node_filter.empty() && node.id != node_filter) continue;
        std::cout << "Auditando triggers de negocio en nodo " << node.id << "...\n";
        petrelmesh::FbConnection conn;
        conn.connect(node, do_patch && !node.sysdba_password.empty());
        auto items = petrelmesh::SchemaAudit::audit_business_triggers(conn, node.user);
        for (const auto& it : items) {
            if (it.has_guard) continue;
            ++unguarded_total;
            std::cout << "  [SIN GUARDIA] " << it.trigger.table_name << "." << it.trigger.name << "\n";
            if (do_patch) {
                if (it.patched_ddl.empty()) {
                    ++patch_failures;
                    std::cerr << "    [ERROR] No se pudo generar parche automatico para "
                              << it.trigger.table_name << "." << it.trigger.name << "\n";
                } else {
                    try {
                        conn.execute_immediate(it.patched_ddl);
                        std::cout << "    -> Parcheado con guardia PETRELMESH_ACTIVE.\n";
                    } catch (const std::exception& ex) {
                        ++patch_failures;
                        std::cerr << "    [ERROR] Fallo aplicando parche a "
                                  << it.trigger.table_name << "." << it.trigger.name << ": " << ex.what() << "\n";
                    }
                }
            }
        }
    }
    if (unguarded_total == 0) {
        std::cout << "Todos los triggers de negocio tienen guardia de replicacion.\n";
    }
    return ((unguarded_total > 0 && !do_patch) || patch_failures > 0) ? 2 : 0;
}

int cmd_audit_sequences(const petrelmesh::AppConfig& cfg, const std::string& node_filter) {
    init_fb_and_log(cfg, true);
    for (const auto& node : cfg.nodes) {
        if (!node_filter.empty() && node.id != node_filter) continue;
        std::cout << "Auditando secuencias en nodo " << node.id << "...\n";
        petrelmesh::FbConnection conn;
        conn.connect(node, false);
        auto seqs = petrelmesh::SchemaAudit::audit_sequences(conn);
        if (seqs.empty()) {
            std::cout << "  Sin secuencias de usuario.\n";
            continue;
        }
        for (const auto& s : seqs) {
            std::cout << "  " << std::left << std::setw(32) << s.name
                      << " val=" << std::setw(12) << s.current_value
                      << " inc=" << s.increment;
            if (s.collision_risk) {
                std::cout << "  [AVISO] INCREMENT=1 (riesgo de colision en multi-master; usar INCREMENT BY N o rangos)";
            }
            std::cout << "\n";
        }
    }
    return 0;
}

int cmd_sync(const petrelmesh::AppConfig& cfg, const std::string& link_id, const std::string& mode) {
    init_fb_and_log(cfg, false);
    std::optional<petrelmesh::InitialSync> choice;
    if (!mode.empty()) choice = petrelmesh::parse_initial_sync(mode);
    petrelmesh::request_sync(cfg, link_id, choice);
    std::cout << "Pedido anotado. El enlace " << link_id << " concilia sus dos nodos en cuanto lo atienda el servicio; el avance se ve con:\n"
                 "  petrelmesh status\n";
    return 0;
}

// Opens each node that takes part in some link; the ones that do not answer are reported and skipped.
int for_each_node(const petrelmesh::AppConfig& cfg, const std::string& only,
                  const std::function<void(const petrelmesh::NodeConfig&, petrelmesh::DbSession&)>& fn) {
    int rc = 0;
    for (const auto& n : cfg.nodes) {
        if (!only.empty() && n.id != only) continue;
        const bool used = std::any_of(cfg.links.begin(), cfg.links.end(), [&](const auto& l) { return l.source == n.id || l.target == n.id; });
        if (!used) continue;
        try {
            petrelmesh::DbSession db;
            db.conn().connect(n);
            if (petrelmesh::ControlSchema::is_installed(db.conn())) fn(n, db);
        } catch (const std::exception& ex) {
            rc = 1;
            std::cerr << n.id << ": " << ex.what() << "\n";
        }
    }
    return rc;
}

int cmd_owed(const petrelmesh::AppConfig& cfg, int limit, bool retry) {
    init_fb_and_log(cfg, false);
    int64_t found = 0;
    const int rc = for_each_node(cfg, "", [&](const petrelmesh::NodeConfig& n, petrelmesh::DbSession& db) {
        for (const auto& o : petrelmesh::list_owed(db, n.id, limit)) {
            ++found;
            std::cout << o.link << "  " << o.table << " [" << o.key << "]  desde " << readable_time(o.since_ms) << ", " << o.attempts << " intento(s)\n    "
                      << (o.error.empty() ? "la fila estaba en uso" : one_line(o.error)) << "\n";
        }
        if (retry) petrelmesh::retry_owed(db);
    });
    if (!found) std::cout << "No hay filas pendientes de aplicar.\n";
    else if (retry) std::cout << "Se vuelven a intentar ahora.\n";
    return rc;
}

int cmd_conflicts(const petrelmesh::AppConfig& cfg, bool all, int limit) {
    init_fb_and_log(cfg, false);
    std::map<int64_t, std::string> names;
    for_each_node(cfg, "", [&](const petrelmesh::NodeConfig& n, petrelmesh::DbSession& db) { names[petrelmesh::read_identity(db)] = n.id; });
    int64_t found = 0;
    const int rc = for_each_node(cfg, "", [&](const petrelmesh::NodeConfig& n, petrelmesh::DbSession& db) {
        for (const auto& c : petrelmesh::list_conflicts(db, n.id, !all, limit, names)) {
            ++found;
            std::cout << c.node << " #" << c.id << (c.status == 'O' ? "  A REVISAR" : c.status == 'R' ? "  resuelto" : "") << "  " << c.table << " [" << c.key
                      << "]\n    quedo la edicion de " << (c.winner.empty() ? "otro nodo" : c.winner) << " (" << readable_time(c.won_ms) << "); se guardo la de "
                      << c.node << " (" << readable_time(c.lost_ms) << "): " << (c.lost_row.empty() ? "un borrado" : c.lost_row) << "\n";
        }
    });
    if (!found) std::cout << (all ? "No hubo conflictos.\n" : "No hay conflictos por revisar (--all muestra todos).\n");
    return rc;
}

// Exit code: 0 no differences, 2 differences found (1 is an error, as in the other commands).
int cmd_compare(const petrelmesh::AppConfig& cfg, const std::string& link_id, const petrelmesh::CompareOptions& opt, size_t limit) {
    init_fb_and_log(cfg, true);
    const auto* link = cfg.find_link(link_id);
    const auto* src_node = link ? cfg.find_node(link->source) : nullptr;
    const auto* dst_node = link ? cfg.find_node(link->target) : nullptr;
    if (!src_node || !dst_node) {
        std::cerr << "Enlace desconocido, o con un nodo que no existe: " << link_id << "\n";
        return 1;
    }
    petrelmesh::FbConnection src, dst;
    petrelmesh::connect_pair_normalized(*src_node, *dst_node, src, dst);
    std::cout << "Comparando " << link->source << " (FB " << src.engine_version_str() << ") con " << link->target << " (FB "
              << dst.engine_version_str() << "), enlace " << link_id << ". No se modifica nada.\n\n";

    const auto results = petrelmesh::NodeComparer::run(src, dst, *link, opt);
    size_t width = 5;
    for (const auto& t : results) width = std::max(width, t.source_table.size());
    size_t equal = 0, different = 0, skipped = 0;
    for (const auto& t : results) {
        std::cout << std::left << std::setw(static_cast<int>(width)) << t.source_table << "  ";
        if (!t.skipped.empty()) {
            ++skipped;
            std::cout << "NO COMPARADA: " << t.skipped << "\n";
            continue;
        }
        std::cout << std::right << std::setw(10) << t.source_rows << " / " << std::left << std::setw(10) << t.target_rows << "  ";
        if (t.diffs.empty()) {
            ++equal;
            std::cout << "igual";
        } else {
            ++different;
            std::cout << (t.truncated ? "AL MENOS " : "") << t.diffs.size() << " DIFERENCIA(S)";
        }
        if (t.in_transit) std::cout << ", " << t.in_transit << " en camino que ya llegaron";
        if (t.duplicate_keys) std::cout << ", " << t.duplicate_keys << " clave(s) repetida(s) sin comparar";
        std::cout << "\n";
        if (!t.ignored_columns.empty()) {
            std::cout << "    columnas que el enlace no replica:";
            for (const auto& c : t.ignored_columns) std::cout << " " << c;
            std::cout << "\n";
        }
        for (size_t i = 0; i < t.diffs.size() && i < limit; ++i) {
            const auto& d = t.diffs[i];
            std::cout << "    " << d.key << ": ";
            if (d.kind == petrelmesh::DiffKind::OnlySource) std::cout << "solo en " << link->source;
            if (d.kind == petrelmesh::DiffKind::OnlyTarget) std::cout << "solo en " << link->target;
            if (d.kind == petrelmesh::DiffKind::Different) {
                std::cout << "distinta en";
                for (const auto& c : d.columns) std::cout << " " << c;
            }
            std::cout << (d.moving ? " (se estaba modificando: no es concluyente)" : "") << "\n";
        }
        if (t.diffs.size() > limit) std::cout << "    ... y " << (t.diffs.size() - limit) << " mas (--limit)\n";
    }
    std::cout << "\nTablas iguales: " << equal << ". Con diferencias: " << different << ". No comparadas: " << skipped << ".\n";

    if (different) {
        src.disconnect();
        dst.disconnect();
        for (const auto& l : cfg.links) {
            if (l.id != link->id && !(l.source == link->target && l.target == link->source)) continue;
            petrelmesh::DbSession a, b;
            a.conn().connect(*cfg.find_node(l.source));
            b.conn().connect(*cfg.find_node(l.target));
            if (!petrelmesh::ControlSchema::is_installed(a.conn()) || !petrelmesh::ControlSchema::is_installed(b.conn())) continue;
            const auto s = petrelmesh::read_link_status(a, b, l);
            if (s.pending || s.owed) {
                std::cout << "El enlace " << l.id << " tiene " << s.pending << " fila(s) por enviar y " << s.owed
                          << " sin aplicar: parte de las diferencias puede ser atraso.\n";
            }
        }
    }
    return different ? 2 : 0;
}

int cmd_status(const petrelmesh::AppConfig& cfg) {
    init_fb_and_log(cfg, false);
    int rc = 0;
    for (const auto& link : cfg.links) {
        std::cout << std::left << std::setw(20) << link.id << " " << link.source << " -> " << link.target;
        if (!link.enabled) {
            std::cout << "  desactivado\n";
            continue;
        }
        try {
            petrelmesh::DbSession src, dst;
            src.conn().connect(*cfg.find_node(link.source));
            dst.conn().connect(*cfg.find_node(link.target));
            if (!petrelmesh::ControlSchema::is_installed(src.conn()) || !petrelmesh::ControlSchema::is_installed(dst.conn())) {
                std::cout << "  sin preparar: ejecute petrelmesh init-db\n";
                continue;
            }
            const auto s = petrelmesh::read_link_status(src, dst, link);
            std::cout << "  FB " << s.source_engine << " / " << s.target_engine << "  ";
            if (s.state == petrelmesh::LinkState::NeedsDecision) std::cout << "ESPERA UNA DECISION";
            else if (s.state == petrelmesh::LinkState::Running) std::cout << "conciliado";
            else std::cout << "falta conciliar";
            std::cout << "  por enviar: " << s.pending << "  sin aplicar: " << s.owed;
            if (s.owed_with_error) std::cout << " (" << s.owed_with_error << " con error)";
            if (s.open_conflicts) std::cout << "  conflictos a revisar: " << s.open_conflicts;
            std::cout << "\n";
            if (!s.note.empty()) std::cout << "    " << s.note << "\n";
            if (const auto h = petrelmesh::PairClaim::holder(link.source < link.target ? src : dst, link.source, link.target)) {
                std::cout << "    Lo atiende " << h->who << "; ultima senal: " << readable_time(h->at_ms) << "\n";
            } else {
                std::cout << "    Ningun proceso lo atiende\n";
            }
        } catch (const std::exception& ex) {
            rc = 1;
            std::cout << "  ERROR: " << ex.what() << "\n";
        }
    }
    return rc;
}

} // namespace

int main(int argc, char* argv[]) {
    if (argc < 2) {
        print_help();
        return 1;
    }

    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);

    const std::string cmd = args[0];
    if (cmd == "--help" || cmd == "-h" || cmd == "help") {
        print_help();
        return 0;
    }
    if (cmd == "--version" || cmd == "-v") {
        std::cout << "petrelmesh " PETRELMESH_VERSION "\n";
        return 0;
    }

    try {
        std::string cfg_path = get_opt(args, "--config", "petrelmesh.toml");

        if (cmd == "run") {
            auto cfg = petrelmesh::load_config_toml(cfg_path);
            init_fb_and_log(cfg, true);
            return petrelmesh::ServiceManager::run_foreground([&](std::atomic<bool>& stop_flag) {
                run_engine(cfg, cfg_path, stop_flag, true);
            });
        }

        if (cmd == "ui") {
            petrelmesh::AppConfig cfg;
            if (fs::exists(cfg_path)) {
                cfg = petrelmesh::load_config_toml(cfg_path);
            }
            cfg.web.enabled = true;
            std::string h = get_opt(args, "--host");
            std::string p = get_opt(args, "--port");
            if (!h.empty()) cfg.web.host = h;
            if (!p.empty()) cfg.web.port = std::stoi(p);
            petrelmesh::validate_config(cfg); // re-check: --host/--port override the loaded config
            init_fb_and_log(cfg, true);
            return petrelmesh::ServiceManager::run_foreground([&](std::atomic<bool>& stop_flag) {
                run_engine(cfg, cfg_path, stop_flag, false);
            });
        }

        if (cmd == "init-db") {
            auto cfg = petrelmesh::load_config_toml(cfg_path);
            return cmd_init_db(cfg, get_opt(args, "--node"));
        }

        if (cmd == "audit-triggers") {
            auto cfg = petrelmesh::load_config_toml(cfg_path);
            return cmd_audit_triggers(cfg, get_opt(args, "--node"), has_flag(args, "--patch"));
        }

        if (cmd == "audit-sequences") {
            auto cfg = petrelmesh::load_config_toml(cfg_path);
            return cmd_audit_sequences(cfg, get_opt(args, "--node"));
        }

        if (cmd == "sync") {
            const std::string link_id = get_opt(args, "--link");
            if (link_id.empty()) {
                std::cerr << "Uso: petrelmesh sync --config <petrelmesh.toml> --link <LINK_ID> [--mode replica|merge]\n"
                             "  Vuelve a conciliar los dos nodos del enlace. Sin --mode hace lo que dice initial_sync.\n"
                             "  --mode replica  donde difieren vale el origen, tambien si la fila esta solo en el destino\n"
                             "  --mode merge    se conservan las filas que tiene uno solo; si difieren, vale la del origen\n";
                return 1;
            }
            return cmd_sync(petrelmesh::load_config_toml(cfg_path), link_id, get_opt(args, "--mode"));
        }

        if (cmd == "owed") {
            return cmd_owed(petrelmesh::load_config_toml(cfg_path), std::stoi(get_opt(args, "--limit", "50")), has_flag(args, "--retry"));
        }

        if (cmd == "conflicts") {
            const auto cfg = petrelmesh::load_config_toml(cfg_path);
            const std::string id = get_opt(args, "--id"), node_id = get_opt(args, "--node");
            const bool resolve = has_flag(args, "--resolve"), restore = has_flag(args, "--restore");
            if (!resolve && !restore) return cmd_conflicts(cfg, has_flag(args, "--all"), std::stoi(get_opt(args, "--limit", "50")));
            const auto* node = cfg.find_node(node_id);
            if (!node || id.empty() || resolve == restore) {
                std::cerr << "Uso: petrelmesh conflicts --node <NODE_ID> --id <N> --resolve|--restore\n"
                             "  --resolve  da por bueno lo que quedo\n"
                             "  --restore  vuelve a escribir la edicion que perdio, como una edicion nueva de ese nodo\n";
                return 1;
            }
            init_fb_and_log(cfg, false);
            if (restore) {
                petrelmesh::restore_conflict(cfg, *node, std::stoll(id));
            } else {
                petrelmesh::DbSession db;
                db.conn().connect(*node);
                if (!petrelmesh::resolve_conflict(db, std::stoll(id))) throw std::runtime_error("No existe el conflicto " + id + " en el nodo " + node_id);
            }
            std::cout << "Listo.\n";
            return 0;
        }

        if (cmd == "compare") {
            const std::string link_id = get_opt(args, "--link");
            if (link_id.empty()) {
                std::cerr << "Uso: petrelmesh compare --config <petrelmesh.toml> --link <LINK_ID> [--table <TABLE>] [--limit 20] [--max 1000] [--wait 5] [--digest auto|server|client]\n"
                             "  --limit  filas distintas que se listan por tabla\n"
                             "  --max    diferencias tras las que se deja de buscar en una tabla\n"
                             "  --wait   segundos antes de volver a mirar lo distinto (0 = no volver a mirar)\n"
                             "  --digest donde se calcula la huella: server evita mandar filas por la red, pero carga mas a los servidores\n";
                return 1;
            }
            auto number = [&](const std::string& flag, int def) {
                const std::string v = get_opt(args, flag);
                const int n = v.empty() ? def : std::stoi(v);
                if (n < 0) throw std::runtime_error(flag + " no puede ser negativo");
                return n;
            };
            petrelmesh::CompareOptions opt;
            opt.table = get_opt(args, "--table");
            opt.max_diffs = static_cast<size_t>(std::max(1, number("--max", 1000)));
            opt.recheck_wait_ms = number("--wait", 5) * 1000;
            if (opt.recheck_wait_ms == 0) opt.recheck_rounds = 0;
            const std::string digest = get_opt(args, "--digest", "auto");
            if (digest == "server") opt.digests = petrelmesh::DigestPlace::Servers;
            else if (digest == "client") opt.digests = petrelmesh::DigestPlace::Client;
            else if (digest != "auto") throw std::runtime_error("--digest debe ser auto, server o client");
            const size_t limit = static_cast<size_t>(number("--limit", 20));
            return cmd_compare(petrelmesh::load_config_toml(cfg_path), link_id, opt, limit);
        }

        if (cmd == "status") {
            auto cfg = petrelmesh::load_config_toml(cfg_path);
            return cmd_status(cfg);
        }

        if (cmd == "service") {
            if (args.size() < 2) {
                std::cerr << "Uso: petrelmesh service <install|uninstall|start|stop|run> --config <petrelmesh.toml> [--name petrelmesh] [--account system|localservice|networkservice|DOMINIO\\usuario] [--account-password <pwd>]\n";
                return 1;
            }
            std::string sub = args[1];
            std::string svc_name = get_opt(args, "--name", "petrelmesh");
            std::string err;
            if (sub == "install") {
                std::string account = get_opt(args, "--account", "");
                std::string account_pwd = petrelmesh::resolve_secret_value(get_opt(args, "--account-password", ""));
                std::string account_lc = account;
                for (char& c : account_lc) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (petrelmesh::ServiceManager::install(svc_name, "Firebird Replicator (" + svc_name + ")", cfg_path, err,
                                                        account, account_pwd)) {
                    std::cout << "Servicio '" << svc_name << "' instalado.\n";
                    if (account_lc.empty() || account_lc == "system" || account_lc == "localsystem") {
                        std::cout << "Aviso: corre como LocalSystem. Recomendado: --account localservice "
                                     "(requiere escritura sobre el directorio de config y logs).\n";
                    }
                    return 0;
                }
                std::cerr << "Error instalando servicio: " << err << "\n";
                return 1;
            }
            if (sub == "uninstall") {
                if (petrelmesh::ServiceManager::uninstall(svc_name, err)) {
                    std::cout << "Servicio '" << svc_name << "' desinstalado.\n";
                    return 0;
                }
                std::cerr << "Error desinstalando servicio: " << err << "\n";
                return 1;
            }
            if (sub == "start") {
                if (petrelmesh::ServiceManager::start_svc(svc_name, err)) {
                    std::cout << "Servicio '" << svc_name << "' iniciado.\n";
                    return 0;
                }
                std::cerr << "Error iniciando servicio: " << err << "\n";
                return 1;
            }
            if (sub == "stop") {
                if (petrelmesh::ServiceManager::stop_svc(svc_name, err)) {
                    std::cout << "Servicio '" << svc_name << "' detenido.\n";
                    return 0;
                }
                std::cerr << "Error deteniendo servicio: " << err << "\n";
                return 1;
            }
            if (sub == "run") {
                return petrelmesh::ServiceManager::run_service_dispatcher(svc_name, [cfg_path](std::atomic<bool>& stop_flag) {
                    // The SCM starts services in System32: resolve relative paths (logging.dir) against the config folder.
                    std::error_code cwd_ec;
                    fs::current_path(fs::absolute(cfg_path).parent_path(), cwd_ec);
                    auto cfg = petrelmesh::load_config_toml(cfg_path);
                    init_fb_and_log(cfg, false);
                    petrelmesh::ServiceManager::notify_service_running();
                    run_engine(cfg, cfg_path, stop_flag, true);
                });
            }
        }

        std::cerr << "Comando desconocido: " << cmd << "\n";
        print_help();
        return 1;
    } catch (const std::exception& ex) {
        std::cerr << "Error: " << ex.what() << "\n";
        return 1;
    }
}
