#pragma once

#include "core/types.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace petrelmesh {

class DbSession;
class LinkCycle;
class PairClaim;

// Keeps one link going: connects, reconciles both nodes when they need it, and moves the changes.
class LinkWorker {
public:
    // `pair` is shared with the link in the opposite direction: only one of them reconciles at a time, and none does
    // anything while another process attends both nodes.
    // `on_applied` is called after writing in the target, whose changes may have to go on to other nodes.
    LinkWorker(const AppConfig& cfg, const LinkConfig& link, std::shared_ptr<PairClaim> pair, std::function<void()> on_applied);
    ~LinkWorker() { stop(); }

    void start();
    void request_stop();
    void stop();
    void pause();
    void resume();
    void wake();

    LinkStatus status() const;
    const LinkConfig& config() const noexcept { return link_; }

private:
    void loop(std::stop_token stop);
    void work(DbSession& src, DbSession& dst, std::stop_token stop);
    bool prepare(DbSession& src, DbSession& dst, LinkCycle& cycle, std::stop_token stop);
    void refresh_counts(DbSession& src, DbSession& dst);
    void set_state(LinkState state, const std::string& note = "");
    bool sleep(std::stop_token stop, int ms); // true if somebody woke it up

    AppConfig cfg_;
    LinkConfig link_;
    std::shared_ptr<PairClaim> pair_;
    std::function<void()> on_applied_;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool wake_ = false;
    std::atomic<bool> paused_{false};
    LinkStatus status_;
    std::jthread thread_;
};

} // namespace petrelmesh
