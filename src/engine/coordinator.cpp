#include "engine/coordinator.hpp"
#include "core/logger.hpp"
#include "engine/db_session.hpp"
#include "engine/node_admin.hpp"
#include "engine/pair_claim.hpp"
#include "schema/control_schema.hpp"
#include "core/messages.hpp"

#include <algorithm>
#include <set>
#include <stdexcept>
#include <utility>

namespace petrelmesh {

struct Coordinator::Engine {
    std::vector<std::shared_ptr<PairClaim>> pairs;
    std::vector<std::unique_ptr<NodeWorker>> nodes;
    std::vector<std::unique_ptr<LinkWorker>> links;
    std::map<std::string, NodePurge> purges;

    explicit Engine(const AppConfig& cfg) {
        std::set<std::string> used;
        std::map<std::pair<std::string, std::string>, std::shared_ptr<PairClaim>> known;
        for (const auto& l : cfg.links) {
            // Also the disabled ones: their triggers go on writing, and what is not numbered piles up, one row per edit.
            used.insert({l.source, l.target});
            auto& pair = known[std::minmax(l.source, l.target)];
            if (!pair) {
                pair = std::make_shared<PairClaim>(cfg, l.source, l.target, [this] {
                    for (auto& n : nodes) n->wake();
                    for (auto& k : links) k->wake();
                });
                pairs.push_back(pair);
            }
            links.push_back(std::make_unique<LinkWorker>(cfg, l, pair, [this, target = l.target] {
                for (auto& n : nodes) if (n->id() == target) n->wake();
            }));
        }
        for (const auto& n : cfg.nodes) {
            if (!used.count(n.id)) continue;
            nodes.push_back(std::make_unique<NodeWorker>(cfg, n, [this, id = n.id] { return attends(id); }, [this, id = n.id] {
                for (auto& l : links) if (l->config().source == id) l->wake();
            }));
            purges.emplace(n.id, NodePurge(cfg, n.id, [](const NodeConfig& other, DbSession& db) { db.conn().connect(other); }));
        }
    }
    // The workers call each other, so none is destroyed while another one runs.
    ~Engine() { stop(); }
    // Whether the changes of the node are for this process to number and to clean up.
    bool attends(const std::string& node) const {
        return std::any_of(pairs.begin(), pairs.end(), [&](const auto& p) { return p->involves(node) && !p->elsewhere(); });
    }
    void start() {
        for (auto& p : pairs) p->start();
        for (auto& n : nodes) n->start();
        for (auto& l : links) l->start();
    }
    void stop() {
        for (auto& l : links) l->request_stop();
        for (auto& n : nodes) n->request_stop();
        for (auto& l : links) l->stop();
        for (auto& n : nodes) n->stop();
        for (auto& p : pairs) p->request_stop();
        for (auto& p : pairs) p->stop();
    }
    LinkWorker* link(const std::string& id) {
        for (auto& l : links) if (l->config().id == id) return l.get();
        return nullptr;
    }
};

std::shared_ptr<Coordinator::Engine> Coordinator::engine() const {
    std::lock_guard<std::mutex> lk(mu_);
    return engine_;
}

void Coordinator::start() {
    std::lock_guard<std::mutex> turn(start_mu_);
    if (running_) return;
    auto e = std::make_shared<Engine>(config_copy());
    {
        std::lock_guard<std::mutex> lk(mu_);
        engine_ = e;
    }
    running_ = true;
    e->start();
    purge_thread_ = std::jthread([this](std::stop_token st) { purge_loop(st); });
    Logger::instance().info("Coordinator", "Running " + std::to_string(e->links.size()) + " links among " + std::to_string(e->nodes.size()) + " nodes");
}

void Coordinator::stop() {
    std::lock_guard<std::mutex> turn(start_mu_);
    if (!running_) return;
    if (auto e = engine()) e->stop();
    if (purge_thread_.joinable()) {
        purge_thread_.request_stop();
        purge_thread_.join();
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        engine_.reset();
    }
    running_ = false;
    Logger::instance().info("Coordinator", "Stopped");
}

void Coordinator::reload(AppConfig cfg) {
    const bool was_running = running_;
    stop();
    {
        std::lock_guard<std::mutex> lk(mu_);
        cfg_ = std::move(cfg);
    }
    if (was_running) start();
}

void Coordinator::set_config_path(const std::string& path) {
    std::lock_guard<std::mutex> lk(mu_);
    config_path_ = path;
}

std::string Coordinator::config_path() const {
    std::lock_guard<std::mutex> lk(mu_);
    return config_path_;
}

AppConfig Coordinator::config_copy() const {
    std::lock_guard<std::mutex> lk(mu_);
    return cfg_;
}

std::vector<LinkStatus> Coordinator::links() const {
    std::vector<LinkStatus> out;
    if (auto e = engine()) {
        for (auto& l : e->links) out.push_back(l->status());
        return out;
    }
    for (const auto& l : config_copy().links) {
        LinkStatus s;
        s.id = l.id;
        s.description = l.description;
        s.source = l.source;
        s.target = l.target;
        s.state = LinkState::Stopped;
        out.push_back(std::move(s));
    }
    return out;
}

std::vector<NodeStatus> Coordinator::nodes() const {
    std::vector<NodeStatus> out;
    if (auto e = engine()) for (auto& n : e->nodes) out.push_back(n->status());
    return out;
}

bool Coordinator::pause_link(const std::string& id) {
    auto e = engine();
    LinkWorker* l = e ? e->link(id) : nullptr;
    if (l && l->config().enabled) l->pause();
    return l && l->config().enabled;
}

bool Coordinator::resume_link(const std::string& id) {
    auto e = engine();
    LinkWorker* l = e ? e->link(id) : nullptr;
    if (l && l->config().enabled) l->resume();
    return l && l->config().enabled;
}

bool Coordinator::wake_link(const std::string& id) {
    auto e = engine();
    LinkWorker* l = e ? e->link(id) : nullptr;
    if (l) l->wake();
    return l != nullptr;
}

void Coordinator::request_sync(const std::string& id, std::optional<InitialSync> mode) {
    petrelmesh::request_sync(config_copy(), id, mode);
    wake_link(id);
}

namespace {

// Calls fn with each node that takes part in some link and answers.
void for_each_node(const AppConfig& cfg, const std::function<void(const NodeConfig&, DbSession&)>& fn) {
    for (const auto& n : cfg.nodes) {
        const bool used = std::any_of(cfg.links.begin(), cfg.links.end(), [&](const auto& l) { return l.source == n.id || l.target == n.id; });
        if (!used) continue;
        try {
            DbSession db;
            db.conn().connect(n);
            if (ControlSchema::is_installed(db.conn())) fn(n, db);
        } catch (const std::exception& ex) {
            Logger::instance().debug("Coordinator", n.id + ": " + ex.what());
        }
    }
}

const NodeConfig& node_of(const AppConfig& cfg, const std::string& id) {
    const NodeConfig* n = cfg.find_node(id);
    if (!n) throw std::runtime_error(msg("Unknown node: {}", id));
    return *n;
}

} // namespace

std::vector<OwedRow> Coordinator::owed(int limit) const {
    std::vector<OwedRow> out;
    for_each_node(config_copy(), [&](const NodeConfig& n, DbSession& db) {
        for (auto& o : list_owed(db, n.id, limit)) out.push_back(std::move(o));
    });
    return out;
}

int64_t Coordinator::retry_owed(const std::string& node, const std::string& link, int table_number, const std::string& key_hex) {
    const AppConfig cfg = config_copy();
    DbSession db;
    db.conn().connect(node_of(cfg, node));
    const int64_t n = petrelmesh::retry_owed(db, link, table_number, key_hex);
    if (auto e = engine()) for (auto& l : e->links) if (l->config().target == node) l->wake();
    return n;
}

std::vector<ConflictRow> Coordinator::conflicts(bool only_open, int limit) const {
    const AppConfig cfg = config_copy();
    std::map<int64_t, std::string> names;
    std::vector<std::pair<std::string, std::unique_ptr<DbSession>>> open;
    for (const auto& n : cfg.nodes) {
        try {
            auto db = std::make_unique<DbSession>();
            db->conn().connect(n);
            if (!ControlSchema::is_installed(db->conn())) continue;
            names[read_identity(*db)] = n.id;
            open.emplace_back(n.id, std::move(db));
        } catch (const std::exception& ex) {
            Logger::instance().debug("Coordinator", n.id + ": " + ex.what());
        }
    }
    std::vector<ConflictRow> out;
    for (auto& [id, db] : open) {
        for (auto& c : list_conflicts(*db, id, only_open, limit, names)) out.push_back(std::move(c));
    }
    std::stable_sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.at_ms > b.at_ms; });
    if (out.size() > static_cast<size_t>(limit)) out.resize(static_cast<size_t>(limit));
    return out;
}

bool Coordinator::resolve_conflict(const std::string& node, int64_t id) {
    const AppConfig cfg = config_copy();
    DbSession db;
    db.conn().connect(node_of(cfg, node));
    return petrelmesh::resolve_conflict(db, id);
}

void Coordinator::restore_conflict(const std::string& node, int64_t id) {
    const AppConfig cfg = config_copy();
    petrelmesh::restore_conflict(cfg, node_of(cfg, node), id);
}

int64_t Coordinator::purge() {
    auto e = engine();
    if (!e) return 0;
    std::lock_guard<std::mutex> turn(purge_mu_); // they remember what they are waiting for
    const AppConfig cfg = config_copy();
    int64_t total = 0;
    for (auto& [id, p] : e->purges) {
        const NodeConfig* n = cfg.find_node(id);
        if (!n || !e->attends(id)) continue;
        try {
            DbSession db;
            db.conn().connect(*n);
            if (!ControlSchema::is_installed(db.conn())) continue;
            const auto r = p.run(db);
            total += r.versions;
            if (!r.waiting_for.empty()) Logger::instance().debug("Purge", id + ": waiting for " + r.waiting_for);
        } catch (const std::exception& ex) {
            Logger::instance().warn("Purge", id + ": " + ex.what());
        }
    }
    return total;
}

void Coordinator::purge_loop(std::stop_token stop) {
    const auto interval = std::chrono::seconds(config_copy().general.gc_interval_sec);
    std::mutex m;
    while (!stop.stop_requested()) {
        {
            std::unique_lock<std::mutex> lk(m);
            purge_cv_.wait_for(lk, stop, interval, [] { return false; });
        }
        if (!stop.stop_requested()) purge();
    }
}

} // namespace petrelmesh
