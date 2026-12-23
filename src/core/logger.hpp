#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace petrelmesh {

enum class LogLevel {
    Trace = 0,
    Debug = 1,
    Info = 2,
    Warn = 3,
    Error = 4
};

LogLevel parse_log_level(const std::string& s);

class Logger {
public:
    static Logger& instance();

    void configure(LogLevel level, const std::string& dir, int max_file_mb = 20, int max_files = 10, bool to_console = true);
    void set_max_bytes_for_test(uint64_t bytes) { std::lock_guard<std::mutex> lk(mu_); max_bytes_ = bytes; }
    void set_level(LogLevel level) { level_.store(level); }
    LogLevel level() const { return level_.load(); }

    void log(LogLevel lvl, const std::string& component, const std::string& msg);
    std::vector<std::string> recent_lines(size_t max_lines = 200) const;

    void trace(const std::string& comp, const std::string& msg) { log(LogLevel::Trace, comp, msg); }
    void debug(const std::string& comp, const std::string& msg) { log(LogLevel::Debug, comp, msg); }
    void info(const std::string& comp, const std::string& msg)  { log(LogLevel::Info, comp, msg); }
    void warn(const std::string& comp, const std::string& msg)  { log(LogLevel::Warn, comp, msg); }
    void error(const std::string& comp, const std::string& msg) { log(LogLevel::Error, comp, msg); }

private:
    Logger() = default;
    ~Logger() = default;
    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    void rotate_if_needed();
    std::string current_timestamp_utc() const;

    std::atomic<LogLevel> level_{LogLevel::Info};
    mutable std::mutex mu_;
    std::string dir_;
    std::string base_path_;
    std::ofstream file_;
    uint64_t max_bytes_ = 20ULL * 1024ULL * 1024ULL;
    int max_files_ = 10;
    bool to_console_ = true;
    uint64_t current_bytes_ = 0;
    std::deque<std::string> ring_;
    static constexpr size_t kMaxRingLines = 300;
};

} // namespace petrelmesh
