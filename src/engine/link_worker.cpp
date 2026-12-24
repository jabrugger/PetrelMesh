#include "engine/link_worker.hpp"
#include "core/config.hpp"
#include "core/logger.hpp"
#include "engine/link_cycle.hpp"
#include "engine/link_plan.hpp"
#include "engine/node_admin.hpp"
#include "engine/pair_claim.hpp"
#include "engine/pair_sync.hpp"
#include "schema/control_schema.hpp"
#include "core/messages.hpp"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <set>
#include <stdexcept>

namespace petrelmesh {

namespace {

using Clock = std::chrono::steady_clock;
constexpr auto kPlanLifetime = std::chrono::minutes(5); // new tables and columns are noticed without restarting
constexpr auto kReconnectForPermissions = std::chrono::seconds(30);
constexpr auto kCountEvery = std::chrono::seconds(10);
constexpr auto kLetGoAfter = std::chrono::seconds(5);   // idle time after which the tables can be altered

std::string utc_iso() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &now);
#else
    gmtime_r(&now, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

} // namespace

LinkWorker::LinkWorker(const AppConfig& cfg, const LinkConfig& link, std::shared_ptr<PairClaim> pair, std::function<void()> on_applied)
    : cfg_(cfg), link_(link), pair_(std::move(pair)), on_applied_(std::move(on_applied)) {
    status_.id = link.id;
    status_.description = link.description;
    status_.source = link.source;
    status_.target = link.target;
    status_.state = link.enabled ? LinkState::Starting : LinkState::Stopped;
}

void LinkWorker::start() {
    if (link_.enabled && !thread_.joinable()) thread_ = std::jthread([this](std::stop_token st) { loop(st); });
}

void LinkWorker::request_stop() {
    thread_.request_stop();
    wake();
}

void LinkWorker::stop() {
    if (!thread_.joinable()) return;
    request_stop();
    thread_.join();
    set_state(LinkState::Stopped);
}

void LinkWorker::pause() {
    paused_ = true;
    set_state(LinkState::Paused);
}

void LinkWorker::resume() {
    paused_ = false;
    set_state(LinkState::Running);
    wake();
}

void LinkWorker::wake() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        wake_ = true;
    }
    cv_.notify_all();
}

bool LinkWorker::sleep(std::stop_token stop, int ms) {
    std::unique_lock<std::mutex> lk(mu_);
    const bool woken = cv_.wait_for(lk, std::chrono::milliseconds(ms), [&] { return wake_ || stop.stop_requested(); });
    wake_ = false;
    return woken;
}

LinkStatus LinkWorker::status() const {
    std::lock_guard<std::mutex> lk(mu_);
    return status_;
}

void LinkWorker::set_state(LinkState state, const std::string& note) {
    std::lock_guard<std::mutex> lk(mu_);
    status_.state = state;
    status_.note = note;
}

void LinkWorker::loop(std::stop_token stop) {
    const std::string who = "Link:" + link_.id;
    int failures = 0;
    while (!stop.stop_requested()) {
        DbSession src, dst;
        const auto started = Clock::now();
        std::string error;
        try {
            work(src, dst, stop);
        } catch (const std::exception& ex) {
            error = ex.what();
        }
        src.disconnect();
        dst.disconnect();
        if (stop.stop_requested()) break;
        if (Clock::now() - started > std::chrono::minutes(1)) failures = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (status_.last_error != error) Logger::instance().error(who, error); // once, not every few seconds
            status_.last_error = error;
            status_.state = LinkState::Reconnecting;
            ++status_.reconnects;
        }
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait_for(lk, std::chrono::seconds(std::min(30, 1 << std::min(failures++, 5))), [&] { return stop.stop_requested(); });
    }
}

// Reconciles if necessary and learns the tables. False when the link cannot work yet.
bool LinkWorker::prepare(DbSession& src, DbSession& dst, LinkCycle& cycle, std::stop_token stop) {
    std::string charset;
    const NodeConfig &a = *cfg_.find_node(link_.source), &b = *cfg_.find_node(link_.target);
    charset = pair_charset(a, b);
    {
        std::lock_guard<std::mutex> turn(pair_->turn());
        PairSync sync(cfg_, link_, src, dst, charset);
        sync.stop_requested = [&] { return stop.stop_requested() || !pair_->held(); };
        sync.on_progress = [&](const std::string& what) { set_state(LinkState::Syncing, what); };
        if (!sync.ensure()) {
            std::string note = sync.report().note;
            if (note.empty()) {
                dst.begin_write(5);
                note = load_cursor(dst, link_.id).note;
                dst.commit();
            }
            set_state(LinkState::NeedsDecision, note);
            return false;
        }
    }
    LinkPlan plan = LinkPlan::build(src.conn(), dst.conn(), link_, find_reverse_link(cfg_, link_), node_charset(src.conn(), a),
                                    node_charset(dst.conn(), b), charset);
    for (const auto& [table, why] : plan.problems) {
        const bool known = std::any_of(cycle.plan().problems.begin(), cycle.plan().problems.end(), [&](const auto& p) { return p.first == table; });
        if (!known) Logger::instance().warn("Link:" + link_.id, table + " does not replicate: " + why);
    }
    src.release_statements();
    dst.release_statements();
    cycle.set_plan(std::move(plan));
    return true;
}

void LinkWorker::work(DbSession& src, DbSession& dst, std::stop_token stop) {
    const std::string who = "Link:" + link_.id;
    connect_pair_normalized(*cfg_.find_node(link_.source), *cfg_.find_node(link_.target), src.conn(), dst.conn());
    for (DbSession* db : {&src, &dst}) {
        db->allow_batches(link_.use_batch_api);
        if (!ControlSchema::is_installed(db->conn())) {
            throw std::runtime_error(msg("Node {} is not prepared to replicate. Run: petrelmesh init-db",
                                         (db == &src ? link_.source : link_.target)));
        }
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        status_.source_engine = src.conn().engine_version_str();
        status_.target_engine = dst.conn().engine_version_str();
    }

    LinkCycle cycle(src, dst, link_);
    if (pair_->held()) cycle.retry_denied();
    const auto connected = Clock::now();
    bool ready = false, let_go = true;
    auto planned = Clock::now(), counted = Clock::time_point{}, busy = Clock::now();
    Clock::duration preparing{};
    while (!stop.stop_requested()) {
        if (paused_) {
            sleep(stop, 500);
            continue;
        }
        if (!pair_->held()) {
            set_state(LinkState::Elsewhere, pair_->note());
            ready = false;
            sleep(stop, 1000);
            continue;
        }
        if (!ready || Clock::now() - planned > kPlanLifetime) {
            const auto began = Clock::now();
            ready = prepare(src, dst, cycle, stop);
            planned = Clock::now();
            preparing = planned - began;
            if (!ready) {
                sleep(stop, 3000);
                continue;
            }
            Logger::instance().debug(who, std::to_string(cycle.plan().tables.size()) + " tables");
        }
        const auto started = Clock::now();
        CycleResult r;
        try {
            r = cycle.run();
        } catch (const NodesReconciling&) {
            ready = false; // waits for its turn there
            continue;
        } catch (const FbError& ex) {
            // A table that changed under our feet: learn it again before giving up.
            if (ex.is_network_error() || Clock::now() - planned < std::chrono::seconds(5)) throw;
            Logger::instance().warn(who, std::string("Reading the tables again after: ") + ex.what());
            ready = false;
            continue;
        }
        // Either the operator asked for something, or another neighbour is filling tables of the source. The latter may
        // go on for hours, table by table: most of the time has to be for working.
        if (r.cursor.state != kActive || (r.again && Clock::now() - planned > std::max<Clock::duration>(5 * preparing, std::chrono::seconds(2)))) {
            ready = false;
            continue;
        }
        if (r.applied > 0) on_applied_();
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!paused_) status_.state = LinkState::Running;
            status_.note.clear();
            status_.last_error.clear();
            status_.sealed = r.head.seal;
            status_.cursor = r.cursor.seal;
            status_.applied += static_cast<uint64_t>(r.applied);
            status_.known += static_cast<uint64_t>(r.known);
            status_.conflicts += static_cast<uint64_t>(r.conflicts);
            status_.parents += static_cast<uint64_t>(r.parents);
            if (r.worked) {
                ++status_.batches;
                status_.last_batch_ms = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
            }
            status_.last_sync_utc = utc_iso();
        }
        if (r.worked) {
            busy = Clock::now();
            let_go = false;
        }
        if (Clock::now() - counted > kCountEvery || r.failed > 0) {
            refresh_counts(src, dst);
            counted = Clock::now();
        }
        if (r.cursor.seal < r.head.seal) continue; // there is more
        // Firebird tells about a new permission only to new connections.
        if (r.denied && Clock::now() - connected > kReconnectForPermissions) return;
        if (!let_go && Clock::now() - busy > kLetGoAfter) {
            src.release_statements();
            dst.release_statements();
            let_go = true;
        }
        sleep(stop, r.deferred > 0 ? std::min(200, link_.poll_interval_ms) : link_.poll_interval_ms);
    }
}

void LinkWorker::refresh_counts(DbSession& src, DbSession& dst) {
    const LinkStatus now = read_link_status(src, dst, link_);
    std::lock_guard<std::mutex> lk(mu_);
    status_.pending = now.pending;
    status_.owed = now.owed;
    status_.owed_with_error = now.owed_with_error;
    status_.open_conflicts = now.open_conflicts;
}

} // namespace petrelmesh
