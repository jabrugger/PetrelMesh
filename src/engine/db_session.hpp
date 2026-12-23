#pragma once

#include "core/types.hpp"
#include "fb/fb_connection.hpp"

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace petrelmesh {

using Row = std::vector<ColumnValue>;

// A statement parameter. Text is converted to whatever type the statement expects.
struct Param {
    std::string text;
    bool null = false;
    Param(std::string s) : text(std::move(s)) {}
    Param(const char* s) : text(s) {}
    Param(int64_t v) : text(std::to_string(v)) {}
    Param(int v) : text(std::to_string(v)) {}
    Param(std::nullopt_t) : null(true) {}
};
using Params = std::vector<Param>;

// A connection with one transaction at a time and its prepared statements.
class DbSession {
public:
    struct Failure {
        size_t index; // position in the list that was sent
        FbError error;
    };

    ~DbSession() { disconnect(); }

    FbConnection& conn() noexcept { return conn_; }
    FbTransaction& tx() { return *tx_; }
    void disconnect();
    // Prepared statements keep the metadata of their tables in use; let them go while there is nothing to do.
    void release_statements() { statements_.clear(); }

    void begin_read() { tx_ = conn_.start_snapshot(); }                       // read only, fixed view
    void begin_seal() { tx_ = conn_.start_snapshot_nowait(); }                // fixed view, never waits
    // Read committed. With 0 it does not wait for anybody.
    void begin_write(int lock_timeout_sec) { tx_ = conn_.start_transaction(false, lock_timeout_sec > 0, lock_timeout_sec); }
    void commit();
    void rollback() noexcept;
    bool in_transaction() const noexcept { return tx_ != nullptr; }

    std::vector<Row> query(const std::string& sql, const Params& params = {});
    void for_each(const std::string& sql, const Params& params, const std::function<bool(Row&)>& fn);
    void execute(const std::string& sql, const Params& params = {}) { query(sql, params); }

    // Runs the statement once per item and returns the ones that failed; the others are kept. In one round trip when
    // the server can (Firebird 4+).
    std::vector<Failure> execute_many(const std::string& sql, const std::vector<Params>& items);
    std::vector<Failure> write_rows(const std::string& sql, const std::vector<const Row*>& rows);

    void allow_batches(bool yes) noexcept { batches_ = yes; }

private:
    FbStatement& prepared(const std::string& sql);
    std::vector<Failure> run_many(const std::string& sql, size_t count, const std::function<bool(size_t)>& batchable,
                                  const std::function<void(Firebird::ThrowStatusWrapper&, Firebird::IMessageMetadata*, unsigned char*, size_t)>& bind);

    FbConnection conn_;
    std::unique_ptr<FbTransaction> tx_;
    std::map<std::string, std::unique_ptr<FbStatement>> statements_;
    bool batches_ = true;
};

} // namespace petrelmesh
