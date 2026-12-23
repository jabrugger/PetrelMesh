#pragma once

#include "core/types.hpp"
#include "engine/link_worker.hpp"
#include "engine/node_worker.hpp"
#include "engine/purge.hpp"

#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace petrelmesh {

// Runs what the configuration says: a worker per node, a worker per link and the purge.
class Coordinator {
public:
    explicit Coordinator(AppConfig cfg) : cfg_(std::move(cfg)) {}
    ~Coordinator() { stop(); }
    Coordinator(const Coordinator&) = delete;
    Coordinator& operator=(const Coordinator&) = delete;

    void start();
    void stop();
    void reload(AppConfig cfg); // starts again with it, if it was running
    bool is_running() const noexcept { return running_.load(); }

    void set_config_path(const std::string& path);
    std::string config_path() const;
    AppConfig config_copy() const;

    std::vector<LinkStatus> links() const;
    std::vector<NodeStatus> nodes() const;
    bool pause_link(const std::string& id);
    bool resume_link(const std::string& id);
    bool wake_link(const std::string& id);
    void request_sync(const std::string& id, std::optional<InitialSync> mode);

    // Of all the nodes that receive something. Those that cannot be reached are left out.
    std::vector<OwedRow> owed(int limit = 200) const;
    int64_t retry_owed(const std::string& node, const std::string& link, int table_number, const std::string& key_hex);
    std::vector<ConflictRow> conflicts(bool only_open, int limit = 100) const;
    bool resolve_conflict(const std::string& node, int64_t id);
    void restore_conflict(const std::string& node, int64_t id);

    // One round now; versions removed.
    int64_t purge();

private:
    struct Engine; // the workers of one configuration
    std::shared_ptr<Engine> engine() const;
    void purge_loop(std::stop_token stop);

    std::mutex start_mu_; // one start or stop at a time
    mutable std::mutex mu_;
    std::string config_path_ = "petrelmesh.toml";
    AppConfig cfg_;
    std::shared_ptr<Engine> engine_;
    std::mutex purge_mu_;
    std::condition_variable_any purge_cv_;
    std::jthread purge_thread_;
    std::atomic<bool> running_{false};
};

} // namespace petrelmesh
