#include "core/logger.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <iostream>

namespace fs = std::filesystem;

namespace petrelmesh {

LogLevel parse_log_level(const std::string& s) {
    std::string u = s;
    std::transform(u.begin(), u.end(), u.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    if (u == "TRACE") return LogLevel::Trace;
    if (u == "DEBUG") return LogLevel::Debug;
    if (u == "WARN" || u == "WARNING") return LogLevel::Warn;
    if (u == "ERROR") return LogLevel::Error;
    return LogLevel::Info;
}

static const char* level_tag(LogLevel lvl) {
    switch (lvl) {
        case LogLevel::Trace: return "TRACE";
        case LogLevel::Debug: return "DEBUG";
        case LogLevel::Info:  return "INFO ";
        case LogLevel::Warn:  return "WARN ";
        case LogLevel::Error: return "ERROR";
    }
    return "INFO ";
}

Logger& Logger::instance() {
    static Logger inst;
    return inst;
}

void Logger::configure(LogLevel level, const std::string& dir, int max_file_mb, int max_files, bool to_console) {
    std::lock_guard<std::mutex> lk(mu_);
    level_.store(level);
    dir_ = dir;
    max_bytes_ = static_cast<uint64_t>(std::max(1, max_file_mb)) * 1024ULL * 1024ULL;
    max_files_ = std::max(1, max_files);
    to_console_ = to_console;

    if (file_.is_open()) file_.close();
    current_bytes_ = 0;

    if (!dir_.empty()) {
        std::error_code ec;
        fs::create_directories(dir_, ec);
        base_path_ = (fs::path(dir_) / "petrelmesh.log").string();
        file_.open(base_path_, std::ios::app | std::ios::binary);
        if (file_.is_open() && fs::exists(base_path_, ec)) {
            current_bytes_ = fs::file_size(base_path_, ec);
        }
    }
}

std::string Logger::current_timestamp_utc() const {
    auto now = std::chrono::system_clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;
    std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm_val{};
#ifdef _WIN32
    gmtime_s(&tm_val, &tt);
#else
    gmtime_r(&tt, &tm_val);
#endif
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                  tm_val.tm_year + 1900, tm_val.tm_mon + 1, tm_val.tm_mday,
                  tm_val.tm_hour, tm_val.tm_min, tm_val.tm_sec,
                  static_cast<int>(ms.count()));
    return buf;
}

void Logger::rotate_if_needed() {
    if (base_path_.empty() || current_bytes_ < max_bytes_) return;
    if (file_.is_open()) file_.close();

    std::error_code ec;
    if (max_files_ <= 1) {
        fs::remove(base_path_ + ".1", ec);
        if (fs::exists(base_path_, ec)) {
            fs::rename(base_path_, base_path_ + ".1", ec);
        }
    } else {
        fs::remove(base_path_ + "." + std::to_string(max_files_), ec);
        for (int i = max_files_ - 1; i >= 1; --i) {
            std::string src = base_path_ + "." + std::to_string(i);
            std::string dst = base_path_ + "." + std::to_string(i + 1);
            if (fs::exists(src, ec)) {
                fs::remove(dst, ec);
                fs::rename(src, dst, ec);
            }
        }
        if (fs::exists(base_path_, ec)) {
            fs::remove(base_path_ + ".1", ec);
            fs::rename(base_path_, base_path_ + ".1", ec);
        }
    }
    file_.open(base_path_, std::ios::trunc | std::ios::binary);
    current_bytes_ = 0;
}

void Logger::log(LogLevel lvl, const std::string& component, const std::string& msg) {
    if (static_cast<int>(lvl) < static_cast<int>(level_.load())) return;
    std::string trimmed = current_timestamp_utc() + " [" + level_tag(lvl) + "] [" + component + "] " + msg;
    std::string line = trimmed + "\n";

    std::lock_guard<std::mutex> lk(mu_);
    ring_.push_back(std::move(trimmed));
    while (ring_.size() > kMaxRingLines) {
        ring_.pop_front();
    }
    if (to_console_) {
        std::ostream& os = (lvl >= LogLevel::Warn) ? std::cerr : std::cout;
        os << line;
        os.flush();
    }
    if (file_.is_open()) {
        rotate_if_needed();
        file_ << line;
        file_.flush();
        current_bytes_ += line.size();
    }
}

std::vector<std::string> Logger::recent_lines(size_t max_lines) const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<std::string> out;
    size_t count = std::min(max_lines, ring_.size());
    out.reserve(count);
    size_t start = ring_.size() - count;
    for (size_t i = start; i < ring_.size(); ++i) {
        out.push_back(ring_[i]);
    }
    return out;
}

} // namespace petrelmesh
