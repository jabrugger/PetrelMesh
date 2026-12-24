#include "engine/pair_claim.hpp"
#include "core/config.hpp"
#include "core/logger.hpp"
#include "engine/db_session.hpp"
#include "schema/control_schema.hpp"
#include "core/messages.hpp"

#include <algorithm>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace petrelmesh {

namespace {

std::string this_process() {
#ifdef _WIN32
    char name[MAX_COMPUTERNAME_LENGTH + 1] = {};
    DWORD size = sizeof(name);
    if (!GetComputerNameA(name, &size)) name[0] = 0;
    const auto pid = GetCurrentProcessId();
#else
    char name[256] = {};
    if (gethostname(name, sizeof(name) - 1) != 0) name[0] = 0;
    const auto pid = getpid();
#endif
    std::string host = name[0] ? name : "?";
    for (char& c : host) if (static_cast<unsigned char>(c) >= 0x80) c = '?';
    return host + " (pid " + std::to_string(pid) + ")";
}

} // namespace

PairClaim::PairClaim(const AppConfig& cfg, const std::string& a, const std::string& b, std::function<void()> on_change)
    : first_(std::min(a, b)), second_(std::max(a, b)), node_(*cfg.find_node(first_)), owner_(ControlSchema::new_identity()),
      on_change_(std::move(on_change)) {}

void PairClaim::start() {
    if (!thread_.joinable()) thread_ = std::jthread([this](std::stop_token st) { loop(st); });
}

void PairClaim::request_stop() { thread_.request_stop(); }

void PairClaim::stop() {
    if (!thread_.joinable()) return;
    request_stop();
    thread_.join();
}

bool PairClaim::held() const {
    std::lock_guard<std::mutex> lk(mu_);
    return renewed_ && Clock::now() - *renewed_ < trusted_for;
}

bool PairClaim::elsewhere() const {
    std::lock_guard<std::mutex> lk(mu_);
    return elsewhere_;
}

std::string PairClaim::note() const {
    std::lock_guard<std::mutex> lk(mu_);
    return note_;
}

std::optional<PairClaim::Holder> PairClaim::holder(DbSession& first, const std::string& a, const std::string& b) {
    first.begin_read();
    const auto rows = first.query("SELECT WHO, AT_MS FROM REPL_CLAIM WHERE NODE_A = ? AND NODE_B = ?", {std::min(a, b), std::max(a, b)});
    first.commit();
    if (rows.empty()) return std::nullopt;
    return Holder{rows[0][0].str_val, rows[0][1].int_val};
}

// True if this process attends the pair from now on, or goes on doing it.
bool PairClaim::attempt(DbSession& db) {
    const std::string here = " WHERE NODE_A = ? AND NODE_B = ?";
    db.begin_write(3);
    const auto rows = db.query("SELECT OWNER, BEAT, WHO FROM REPL_CLAIM" + here, {first_, second_});
    if (rows.empty()) {
        // If another process does the same at this moment, one of them fails and looks again.
        db.execute("INSERT INTO REPL_CLAIM (NODE_A, NODE_B, OWNER, BEAT, WHO, AT_MS) VALUES (?, ?, ?, 0, ?, ?)",
                   {first_, second_, owner_, this_process(), utc_now_ms()});
        db.commit();
        return true;
    }
    const int64_t owner = rows[0][0].int_val, beat = rows[0][1].int_val;
    if (owner != owner_) {
        if (owner != seen_owner_ || beat != seen_beat_) {
            seen_owner_ = owner;
            seen_beat_ = beat;
            seen_at_ = Clock::now();
        }
        if (Clock::now() - seen_at_ < taken_after) {
            db.commit();
            std::lock_guard<std::mutex> lk(mu_);
            note_ = msg("Another PetrelMesh attends these nodes: {}", rows[0][2].str_val);
            return false;
        }
    }
    const auto done = db.query("UPDATE REPL_CLAIM SET OWNER = ?, BEAT = BEAT + 1, WHO = ?, AT_MS = ?" + here +
                               " AND OWNER = ? AND BEAT = ? RETURNING BEAT",
                               {owner_, this_process(), utc_now_ms(), first_, second_, owner, beat});
    db.commit();
    return !done.empty() && !done[0][0].is_null();
}

void PairClaim::loop(std::stop_token stop) {
    const std::string who = "Pair:" + first_ + "/" + second_;
    DbSession db;
    bool had = false;
    std::string told;
    while (!stop.stop_requested()) {
        const auto began = Clock::now();
        std::string problem;
        bool mine = false, answered = false, moved = false;
        try {
            if (!db.conn().is_connected()) {
                db.conn().connect(node_);
                if (!ControlSchema::is_installed(db.conn())) {
                    throw std::runtime_error(msg("Node {} is not prepared to replicate. Run: petrelmesh init-db", first_));
                }
            }
            mine = attempt(db);
            answered = true;
        } catch (const std::exception& ex) {
            problem = ex.what();
            db.disconnect();
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            moved = elsewhere_ != (answered && !mine);
            elsewhere_ = answered && !mine;
            if (mine) {
                renewed_ = began;
                note_.clear();
            } else if (answered) {
                renewed_.reset(); // somebody else has it: there is nothing to trust
            } else {
                note_ = problem;
            }
            problem = note_;
        }
        const bool have = held();
        if (have && !had) Logger::instance().info(who, "This process attends the links between both nodes");
        if (!have && had) Logger::instance().warn(who, "This process stops attending the links between both nodes: " + problem);
        else if (!have && !problem.empty() && problem != told) Logger::instance().warn(who, problem);
        told = problem;
        if (have != had || moved) on_change_();
        had = have;
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait_for(lk, stop, renew_every, [] { return false; });
    }
    try {
        if (db.conn().is_connected()) {
            db.begin_write(3);
            db.execute("DELETE FROM REPL_CLAIM WHERE NODE_A = ? AND NODE_B = ? AND OWNER = ?", {first_, second_, owner_});
            db.commit();
        }
    } catch (const std::exception& ex) {
        Logger::instance().debug(who, ex.what()); // it will expire
    }
    std::lock_guard<std::mutex> lk(mu_);
    renewed_.reset();
}

} // namespace petrelmesh
