#pragma once

// What the tests against a real Firebird share: where the databases go, how to look into them, and REQUIRE.
//   PETRELMESH_TEST_FBCLIENT  client library
//   PETRELMESH_TEST_HOST      server; empty to open the files with the embedded engine
//   PETRELMESH_TEST_DB_DIR    folder for the databases, as the server sees it
//   PETRELMESH_TEST_USER, PETRELMESH_TEST_PASSWORD

#include "core/logger.hpp"
#include "core/types.hpp"
#include "engine/db_session.hpp"
#include "fb/fb_connection.hpp"
#include "fb/fb_library.hpp"
#include "fb/fb_values.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#define REQUIRE(cond) do { if (!(cond)) { std::cerr << "FAILED: " #cond " at " << __FILE__ << ":" << __LINE__ << "\n"; std::exit(1); } } while (0)
// Compares and shows both values when they differ.
#define REQUIRE_EQ(a, b) do { const auto va_ = (a); const auto vb_ = (b); if (!(va_ == vb_)) { \
    std::cerr << "FAILED: " #a " == " #b " at " << __FILE__ << ":" << __LINE__ << "\n  left:  " << va_ << "\n  right: " << vb_ << "\n"; std::exit(1); } } while (0)

namespace petrelmesh::test {

namespace fs = std::filesystem;

inline std::string env_or(const char* name, const std::string& fallback) {
    const char* v = std::getenv(name);
    return (v && *v) ? std::string(v) : fallback;
}

inline unsigned long process_id() {
#ifdef _WIN32
    return static_cast<unsigned long>(_getpid());
#else
    return static_cast<unsigned long>(getpid());
#endif
}

struct Env {
    std::string fbclient_path = env_or("PETRELMESH_TEST_FBCLIENT", "");
    std::string host = env_or("PETRELMESH_TEST_HOST", "");
    std::string user = env_or("PETRELMESH_TEST_USER", "SYSDBA");
    std::string password = env_or("PETRELMESH_TEST_PASSWORD", "masterkey");
    std::string tag; // of this run
    fs::path tmp;    // folder of this run in this machine
    std::string dir; // folder for the databases, as the server sees it

    Env() {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        tag = std::to_string(process_id()) + "_" + std::to_string(ms);
        const std::string given = env_or("PETRELMESH_TEST_DB_DIR", "");
        tmp = (host.empty() && !given.empty() ? fs::path(given) : fs::temp_directory_path()) / ("petrelmesh_test_" + tag);
        fs::create_directories(tmp);
        dir = host.empty() ? tmp.string() : given;
    }
    ~Env() {
        std::error_code ec;
        fs::remove_all(tmp, ec);
    }

    std::string database(const std::string& name) const {
        if (host.empty()) return (fs::path(dir) / (name + ".fdb")).string();
        return host + ":" + dir + (dir.empty() || dir.back() == '/' || dir.back() == '\\' ? "" : "/") + "pm_" + tag + "_" + name + ".fdb";
    }

    NodeConfig node(const std::string& id, const std::string& charset = "UTF8") const {
        NodeConfig n;
        n.id = id;
        n.database = database(id);
        n.user = n.sysdba_user = user;
        n.password = n.sysdba_password = password;
        n.charset = charset;
        return n;
    }
};

inline void sql(FbConnection& c, const std::string& text) { c.execute_immediate(text); }

inline std::vector<Row> rows(FbConnection& c, const std::string& text) {
    auto tx = c.start_transaction(true);
    auto r = c.prepare(*tx, text)->fetch_all_raw(c, *tx);
    tx->commit();
    return r;
}

inline int64_t number(FbConnection& c, const std::string& text) {
    const auto r = rows(c, text);
    return r.empty() || r[0].empty() || r[0][0].is_null() ? INT64_MIN : r[0][0].int_val;
}

// Every value of the result, "|" between columns and "\n" between rows.
inline std::string table(FbConnection& c, const std::string& text) {
    std::string out;
    for (const auto& r : rows(c, text)) {
        for (size_t i = 0; i < r.size(); ++i) {
            if (i) out += "|";
            if (r[i].is_null()) out += "<null>";
            else if (r[i].kind == ColumnValue::Kind::Blob) out += std::string(r[i].bytes_val.begin(), r[i].bytes_val.end());
            else out += value_to_pk_string(r[i]);
        }
        out += "\n";
    }
    return out;
}

inline void wait_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

template <typename F>
void wait_until(const char* what, F condition, int seconds = 30) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    while (!condition()) {
        if (std::chrono::steady_clock::now() > end) {
            std::cerr << "FAILED: waited " << seconds << " s until " << what << "\n";
            std::exit(1);
        }
        wait_ms(50);
    }
}

// Runs all of them, or only the one named in the command line.
inline int run_tests(int argc, char** argv, const std::vector<std::pair<std::string, void (*)(const Env&)>>& tests) {
    const std::string only = argc > 1 ? argv[1] : "";
    std::cout << std::unitbuf;
    try {
        Env env;
        Logger::instance().configure(env_or("PETRELMESH_TEST_LOG", "") == "DEBUG" ? LogLevel::Debug : LogLevel::Error, "", 10, 2, true);
        FbLibrary::instance().load(env.fbclient_path);
        int run = 0;
        for (const auto& [name, fn] : tests) {
            if (!only.empty() && name != only) continue;
            fn(env);
            ++run;
        }
        if (run == 0) {
            std::cerr << "There is no test called " << only << "\n";
            return 1;
        }
        std::cout << "ALL TESTS PASSED\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "UNCAUGHT: " << ex.what() << "\n";
        return 1;
    }
}

} // namespace petrelmesh::test
