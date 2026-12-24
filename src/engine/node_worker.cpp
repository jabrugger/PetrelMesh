#include "engine/node_worker.hpp"
#include "core/logger.hpp"
#include "engine/node_state.hpp"
#include "schema/capture.hpp"
#include "schema/control_schema.hpp"
#include "core/messages.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <stdexcept>

namespace petrelmesh {

namespace {
using Clock = std::chrono::steady_clock;
constexpr auto kBetweenBatches = std::chrono::milliseconds(100); // groups what a busy application commits
constexpr auto kClockCheck = std::chrono::minutes(1);
}

NodeWorker::NodeWorker(const AppConfig& cfg, const NodeConfig& node, std::function<bool()> allowed, std::function<void()> on_sealed)
    : general_(cfg.general), node_(node), allowed_(std::move(allowed)), on_sealed_(std::move(on_sealed)) {
    for (const auto& l : cfg.links) {
        if (l.enabled && (l.source == node.id || l.target == node.id)) {
            poll_ms_ = poll_ms_ ? std::min(poll_ms_, l.poll_interval_ms) : l.poll_interval_ms;
        }
    }
    status_.id = node.id;
}

void NodeWorker::start() {
    if (!thread_.joinable()) thread_ = std::jthread([this](std::stop_token st) { loop(st); });
}

void NodeWorker::request_stop() {
    thread_.request_stop();
    wake();
}

void NodeWorker::stop() {
    if (!thread_.joinable()) return;
    request_stop();
    thread_.join();
}

void NodeWorker::wake() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        wake_ = true;
    }
    cv_.notify_all();
}

NodeStatus NodeWorker::status() const {
    std::lock_guard<std::mutex> lk(mu_);
    return status_;
}

void NodeWorker::loop(std::stop_token stop) {
    const std::string who = "Node:" + node_.id;
    int failures = 0;
    while (!stop.stop_requested()) {
        if (!allowed_()) {
            std::unique_lock<std::mutex> lk(mu_);
            status_.connected = false;
            status_.last_error.clear();
            cv_.wait_for(lk, std::chrono::seconds(1), [&] { return wake_ || stop.stop_requested(); });
            wake_ = false;
            continue;
        }
        DbSession db;
        try {
            db.conn().connect(node_);
            work(db, stop);
            failures = 0;
        } catch (const std::exception& ex) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (status_.connected) failures = 0; // it had been working
                status_.connected = false;
                if (status_.last_error != ex.what()) Logger::instance().error(who, ex.what()); // once, not every few seconds
                status_.last_error = ex.what();
            }
        }
        db.disconnect();
        std::unique_lock<std::mutex> lk(mu_);
        if (stop.stop_requested()) break;
        cv_.wait_for(lk, std::chrono::seconds(std::min(30, 1 << std::min(failures++, 5))), [&] { return stop.stop_requested(); });
    }
    std::lock_guard<std::mutex> lk(mu_);
    status_.connected = false;
}

void NodeWorker::work(DbSession& db, std::stop_token stop) {
    const std::string who = "Node:" + node_.id;
    if (!ControlSchema::is_installed(db.conn())) {
        throw std::runtime_error(msg("The node is not prepared to replicate. Run: petrelmesh init-db --node {}", node_.id));
    }
    if (claim_node(db, node_.id)) Logger::instance().info(who, "The database belonged to another node; it got a new identity");
    check_clock(db);
    std::unique_ptr<FbEventWatcher> events;
    if (general_.use_events) {
        events = std::make_unique<FbEventWatcher>(db.conn(), kCaptureEvent);
        if (!events->start()) {
            Logger::instance().warn(who, "Firebird events are not available; looking for changes every " + std::to_string(poll_ms_) +
                " ms instead. They use a second port: set RemoteAuxPort in firebird.conf and open it in the firewall or container");
            events.reset();
        }
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        status_.connected = true;
        status_.engine = db.conn().engine_version_str();
        status_.events = events != nullptr;
        status_.last_error.clear();
    }
    Logger::instance().info(who, "Connected (Firebird " + db.conn().engine_version_str() + ")");

    auto clock_checked = Clock::now();
    while (!stop.stop_requested() && allowed_()) {
        if (Clock::now() - clock_checked > kClockCheck) {
            check_clock(db);
            clock_checked = Clock::now();
        }
        if (events && !events->rearm()) { // before looking for changes, so that none is missed
            Logger::instance().warn(who, "Firebird events stopped working; looking for changes every " + std::to_string(poll_ms_) + " ms");
            events.reset();
            std::lock_guard<std::mutex> lk(mu_);
            status_.events = false;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            wake_ = false;
        }
        const auto started = Clock::now();
        const SealResult r = seal_changes(db, clock_offset_ms_);
        if (r.seal > 0) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                status_.sealed = r.seal;
            }
            on_sealed_();
        }
        const auto next = r.seal > 0 || r.skipped > 0 ? started + kBetweenBatches : started + std::chrono::milliseconds(poll_ms_);
        const bool soon = r.seal > 0 || r.skipped > 0;
        while (!stop.stop_requested() && Clock::now() < next) {
            if (soon) {
                std::this_thread::sleep_until(next);
                break;
            }
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (wake_) break;
            }
            if (events && events->was_notified()) break;
            const auto slice = std::min<Clock::duration>(next - Clock::now(), std::chrono::milliseconds(20));
            if (events) events->wait_for_event(20, [&] { return stop.stop_requested(); });
            else std::this_thread::sleep_for(std::max<Clock::duration>(slice, Clock::duration::zero()));
        }
    }
    if (events) events->stop();
}

void NodeWorker::check_clock(DbSession& db) {
    const ClockReading c = read_clock(db);
    clock_offset_ms_ = c.offset_ms;
    {
        std::lock_guard<std::mutex> lk(mu_);
        status_.clock_error_ms = c.error_ms;
    }
    const int64_t error = std::llabs(c.error_ms);
    const std::string what = "The clock of the server differs " + std::to_string(c.error_ms / 1000) + " s from this computer's";
    if (error > general_.clock_max_sec * 1000LL) {
        throw std::runtime_error(msg("The clock of the server differs {} s from this computer's (maximum {}): no changes are sent until it is corrected, because it decides which edit stays",
                                     c.error_ms / 1000, general_.clock_max_sec));
    }
    if (error > general_.clock_warn_sec * 1000LL) Logger::instance().warn("Node:" + node_.id, what + "; it is corrected, but both should be synchronized");
}

} // namespace petrelmesh
