#pragma once

#include "core/types.hpp"

#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

namespace petrelmesh {

class DbSession;

// Gives versions and numbers to the changes of one node as soon as they are committed.
class NodeWorker {
public:
    // It works only while `allowed`.
    // `on_sealed` is called after each new batch, to wake up the links that leave from this node.
    NodeWorker(const AppConfig& cfg, const NodeConfig& node, std::function<bool()> allowed, std::function<void()> on_sealed);
    ~NodeWorker() { stop(); }

    void start();
    void request_stop();
    void stop();
    void wake(); // there may be something to number: a link has just applied changes here

    NodeStatus status() const;
    const std::string& id() const noexcept { return node_.id; }

private:
    void loop(std::stop_token stop);
    void work(DbSession& db, std::stop_token stop);
    void check_clock(DbSession& db);

    GeneralConfig general_;
    NodeConfig node_;
    int poll_ms_ = 0; // the shortest of its links
    std::function<bool()> allowed_;
    std::function<void()> on_sealed_;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool wake_ = false;
    NodeStatus status_;
    int64_t clock_offset_ms_ = 0;
    std::jthread thread_;
};

} // namespace petrelmesh
