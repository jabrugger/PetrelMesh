#pragma once

#include "core/types.hpp"

#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace petrelmesh {

class DbSession;

// Only one process attends the links between two nodes: two of them reconciling at once is not safe. The one that does
// it says so in REPL_CLAIM, in the node whose name goes first, and repeats it every few seconds. Another process takes
// its place only after seeing no news for a while. Each one measures that with its own watch, so clocks do not matter.
class PairClaim {
public:
    // Whoever holds it stops trusting it before anybody else may take it.
    static inline std::chrono::milliseconds renew_every{5000};
    static inline std::chrono::milliseconds trusted_for{25000};
    static inline std::chrono::milliseconds taken_after{40000};

    struct Holder {
        std::string who;    // computer and process
        int64_t at_ms = 0;  // when it last said so, by its clock: only to be shown
    };

    PairClaim(const AppConfig& cfg, const std::string& a, const std::string& b, std::function<void()> on_change);
    ~PairClaim() { stop(); }

    void start();
    void request_stop();
    void stop(); // lets it go, so that another process does not have to wait

    bool held() const;
    // Another process has it, or it is not known yet. When the node that would tell does not answer it is false: there is
    // no reason to leave the changes of the other node without a number, and numbering twice at once does no harm.
    bool elsewhere() const;
    std::string note() const; // why it is not held
    bool involves(const std::string& node) const { return first_ == node || second_ == node; }
    std::mutex& turn() noexcept { return turn_; } // of the two links of the pair, inside this process

    static std::optional<Holder> holder(DbSession& first, const std::string& a, const std::string& b);

private:
    using Clock = std::chrono::steady_clock;
    void loop(std::stop_token stop);
    bool attempt(DbSession& db);

    std::string first_, second_;
    NodeConfig node_;
    int64_t owner_ = 0;
    std::function<void()> on_change_;
    std::mutex turn_;

    // What was seen of another process, only used by the thread.
    int64_t seen_owner_ = 0, seen_beat_ = -1;
    Clock::time_point seen_at_{};

    mutable std::mutex mu_;
    std::condition_variable_any cv_;
    std::optional<Clock::time_point> renewed_; // when the last successful renewal began
    std::string note_;
    bool elsewhere_ = true;
    std::jthread thread_;
};

} // namespace petrelmesh
