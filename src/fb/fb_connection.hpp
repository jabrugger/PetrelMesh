#pragma once

#include "core/types.hpp"
#include "fb/fb_library.hpp"

#include <firebird/Interface.h>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

namespace petrelmesh {

class FbError : public std::runtime_error {
public:
    FbError(long primary_code,
            std::vector<long> all_codes,
            std::vector<std::string> strings,
            const std::string& message);

    long code() const noexcept { return code_; }
    const std::vector<long>& all_codes() const noexcept { return all_codes_; }
    const std::vector<std::string>& strings() const noexcept { return strings_; }

    bool has_code(long c) const noexcept;
    bool is_network_error() const noexcept;
    bool is_transient_lock_error() const noexcept;
    bool is_foreign_key_error() const noexcept;
    bool is_permission_error() const noexcept;
    bool is_pk_or_unique_error() const noexcept;

    // Best-effort extraction of violated constraint name from status strings / message
    std::string extract_constraint_name() const;

    static FbError from_fb_exception(const Firebird::FbException& ex, const std::string& context = "");
    static FbError from_status(Firebird::IStatus* st, const std::string& context = "");

private:
    long code_ = 0;
    std::vector<long> all_codes_;
    std::vector<std::string> strings_;
};

class FbTransaction;
class FbStatement;

class FbConnection {
public:
    FbConnection() = default;
    ~FbConnection();
    FbConnection(const FbConnection&) = delete;
    FbConnection& operator=(const FbConnection&) = delete;
    FbConnection(FbConnection&& other) noexcept;
    FbConnection& operator=(FbConnection&& other) noexcept;

    void connect(const NodeConfig& cfg, bool as_sysdba = false);
    void create_database(const std::string& db_path,
                         const std::string& user,
                         const std::string& password,
                         const std::string& charset = "ISO8859_1",
                         int page_size = 8192);
    void disconnect();
    void drop_database(); // and disconnects
    bool is_connected() const noexcept { return att_ != nullptr; }

    Firebird::IAttachment* raw() const noexcept { return att_; }
    const std::string& engine_version_str() const noexcept { return engine_version_; }
    int engine_major() const noexcept { return engine_major_; }
    int engine_minor() const noexcept { return engine_minor_; }

    void set_session_context(const std::string& name, const std::string& value);
    void execute_immediate(const std::string& sql);
    void execute_in_tx(FbTransaction& tx, const std::string& sql);

    void set_default_lock_timeout(int sec) noexcept { default_lock_timeout_sec_ = sec; }
    int default_lock_timeout() const noexcept { return default_lock_timeout_sec_; }

    std::unique_ptr<FbTransaction> start_transaction(bool read_only = false, bool wait = true, int lock_timeout_sec = -1);
    // Read-only and with a fixed view: every statement sees the database as it was when the transaction started.
    std::unique_ptr<FbTransaction> start_snapshot();
    // For writing with a fixed view. Does not wait for anybody: a busy row is an error at once.
    std::unique_ptr<FbTransaction> start_snapshot_nowait();
    std::unique_ptr<FbStatement> prepare(FbTransaction& tx, const std::string& sql);

private:
    void query_engine_version();

    Firebird::IAttachment* att_ = nullptr;
    std::string engine_version_;
    int engine_major_ = 0;
    int engine_minor_ = 0;
    int default_lock_timeout_sec_ = 10;
};

// Connects src and dst normalizing both sides to UTF8 if their configured charsets differ
// (and neither is empty or NONE), then sets PETRELMESH_ACTIVE=1 on both, which business
// triggers may look at to know that PetrelMesh is writing.
// The charset that both connections will use.
std::string pair_charset(const NodeConfig& src_cfg, const NodeConfig& dst_cfg);
void connect_pair_normalized(const NodeConfig& src_cfg,
                             const NodeConfig& dst_cfg,
                             FbConnection& src,
                             FbConnection& dst);

class FbTransaction {
public:
    FbTransaction(Firebird::IAttachment* att, bool read_only = false, bool wait = true, int lock_timeout_sec = 10,
                  bool snapshot = false);
    ~FbTransaction();
    FbTransaction(const FbTransaction&) = delete;
    FbTransaction& operator=(const FbTransaction&) = delete;

    void commit();
    void rollback();
    bool is_active() const noexcept { return tx_ != nullptr && !finished_; }
    Firebird::ITransaction* raw() const noexcept { return tx_; }

private:
    Firebird::ITransaction* tx_ = nullptr;
    bool finished_ = false;
};

class FbStatement {
public:
    FbStatement(Firebird::IAttachment* att, Firebird::ITransaction* tx, const std::string& sql);
    ~FbStatement();
    FbStatement(const FbStatement&) = delete;
    FbStatement& operator=(const FbStatement&) = delete;

    Firebird::IMessageMetadata* input_meta();
    Firebird::IMessageMetadata* output_meta();

    void execute(FbTransaction& tx, const unsigned char* in_buf = nullptr);
    uint64_t affected_records();

    // Calls fn for each row without keeping the result in memory. fn may move the values out.
    void for_each_row(FbConnection& conn, FbTransaction& tx, const unsigned char* in_buf,
                      const std::function<void(std::vector<ColumnValue>&)>& fn);
    // The same, until fn returns false.
    void for_each_row_while(FbConnection& conn, FbTransaction& tx, const unsigned char* in_buf,
                            const std::function<bool(std::vector<ColumnValue>&)>& fn);
    std::vector<RowData> fetch_all(FbConnection& conn, FbTransaction& tx, const unsigned char* in_buf = nullptr);
    std::vector<std::vector<ColumnValue>> fetch_all_raw(FbConnection& conn, FbTransaction& tx, const unsigned char* in_buf = nullptr);

    Firebird::IBatch* create_batch(bool multi_error = true, bool record_counts = true);
    Firebird::IStatement* raw() const noexcept { return stmt_; }

private:
    Firebird::IStatement* stmt_ = nullptr;
    Firebird::IMessageMetadata* in_meta_ = nullptr;
    Firebird::IMessageMetadata* out_meta_ = nullptr;
};

// Optional Firebird POST_EVENT listener to wake up polling workers immediately.
class FbEventWatcher {
public:
    FbEventWatcher(FbConnection& conn, const std::string& event_name);
    ~FbEventWatcher();
    FbEventWatcher(const FbEventWatcher&) = delete;
    FbEventWatcher& operator=(const FbEventWatcher&) = delete;

    bool start();
    void stop();
    // Firebird notifies once for each request: after a notification, asks for the next one. What was posted meanwhile
    // is notified at once. False if events are no longer available.
    bool rearm();
    // Wait up to `timeout_ms` for an event notification or predicate `stop_pred()`.
    template <typename Pred>
    bool wait_for_event(int timeout_ms, Pred stop_pred) {
        std::unique_lock<std::mutex> lk(mu_);
        return cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&]() {
            return notified_ || stop_pred();
        });
    }
    bool was_notified() const {
        std::lock_guard<std::mutex> lk(mu_);
        return notified_;
    }

private:
    struct CallbackImpl;
    FbConnection& conn_;
    std::string event_name_;
    Firebird::IEvents* events_ = nullptr;
    CallbackImpl* callback_ = nullptr;
    std::vector<unsigned char> epb_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool notified_ = false;
};

} // namespace petrelmesh
