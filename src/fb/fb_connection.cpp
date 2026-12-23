#include "fb/fb_connection.hpp"
#include "fb/fb_values.hpp"
#include "core/config.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace petrelmesh {

namespace {

void parse_status_vector(const ISC_STATUS* vec,
                         std::vector<long>& out_codes,
                         std::vector<std::string>& out_strings)
{
    if (!vec) return;
    size_t i = 0;
    while (i < 63 && vec[i] != isc_arg_end) {
        long tag = static_cast<long>(vec[i++]);
        if (tag == isc_arg_gds) {
            long code = static_cast<long>(vec[i++]);
            if (code != 0) out_codes.push_back(code);
        } else if (tag == isc_arg_string || tag == isc_arg_interpreted || tag == isc_arg_sql_state) {
            const char* s = reinterpret_cast<const char*>(vec[i++]);
            if (s && tag != isc_arg_sql_state) out_strings.emplace_back(s);
        } else if (tag == isc_arg_cstring) {
            if (i + 1 >= 64) break;
            size_t len = static_cast<size_t>(vec[i++]);
            const char* s = reinterpret_cast<const char*>(vec[i++]);
            if (s && len > 0) out_strings.emplace_back(s, len);
        } else {
            // numeric or other single-slot arg
            ++i;
        }
    }
}

std::string format_fb_status(Firebird::IStatus* st, const std::string& context) {
    char buf[2048]{};
    FbLibrary::instance().util()->formatStatus(buf, sizeof(buf) - 1, st);
    std::string msg = buf;
    if (!context.empty()) {
        return context + ": " + msg;
    }
    return msg;
}

std::string upper_copy(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

std::string safe_sql_context(const std::string& sql) {
    std::string out;
    out.reserve(std::min<size_t>(sql.size(), 120));
    const size_t n = sql.size();
    auto is_word = [](unsigned char c) { return std::isalnum(c) || c == '_'; };

    for (size_t i = 0; i < n && out.size() < 120; ++i) {
        if (i + 8 <= n) {
            bool prev_ok = (i == 0) || !is_word(static_cast<unsigned char>(sql[i - 1]));
            bool next_ok = (i + 8 == n) || !is_word(static_cast<unsigned char>(sql[i + 8]));
            if (prev_ok && next_ok && upper_copy(sql.substr(i, 8)) == "PASSWORD") {
                out += "PASSWORD ";
                i += 8;
                while (i < n && (sql[i] == ' ' || sql[i] == '\t' || sql[i] == '\r' || sql[i] == '\n')) ++i;
                if (i < n && sql[i] == '\'') {
                    ++i;
                    while (i < n) {
                        if (sql[i] == '\'') {
                            if (i + 1 < n && sql[i + 1] == '\'') {
                                i += 2;
                                continue;
                            }
                            break;
                        }
                        ++i;
                    }
                } else {
                    while (i < n && !std::isspace(static_cast<unsigned char>(sql[i]))) ++i;
                    if (i < n) --i;
                }
                out += "'***'";
                continue;
            }
        }
        out.push_back(sql[i]);
    }
    if (out.size() > 120) out.resize(120);
    return out;
}

} // namespace

FbError::FbError(long primary_code,
                 std::vector<long> all_codes,
                 std::vector<std::string> strings,
                 const std::string& message)
    : std::runtime_error(message)
    , code_(primary_code)
    , all_codes_(std::move(all_codes))
    , strings_(std::move(strings)) {}

bool FbError::has_code(long c) const noexcept {
    if (code_ == c) return true;
    return std::find(all_codes_.begin(), all_codes_.end(), c) != all_codes_.end();
}

bool FbError::is_network_error() const noexcept {
    return has_code(isc_network_error) ||
           has_code(isc_net_read_err) ||
           has_code(isc_net_write_err) ||
           has_code(isc_lost_db_connection) ||
           has_code(isc_att_shutdown) ||
           has_code(isc_net_connect_err) ||
           has_code(isc_net_connect_listen_err) ||
           has_code(isc_shutdown) ||
           has_code(isc_conn_lost);
}

bool FbError::is_transient_lock_error() const noexcept {
    return has_code(isc_deadlock) ||
           has_code(isc_lock_conflict) ||
           has_code(isc_lock_timeout) ||
           has_code(isc_update_conflict);
}

bool FbError::is_foreign_key_error() const noexcept {
    return has_code(isc_foreign_key) ||
           has_code(isc_foreign_key_target_doesnt_exist) ||
           has_code(isc_foreign_key_notfound);
}

bool FbError::is_permission_error() const noexcept { return has_code(isc_no_priv); }

bool FbError::is_pk_or_unique_error() const noexcept {
    return has_code(isc_unique_key_violation) || has_code(isc_no_dup);
}

std::string FbError::extract_constraint_name() const {
    if (!strings_.empty()) {
        // On isc_foreign_key, strings_[0] is the constraint name (e.g. "FK_ORDERS_CUST").
        std::string s = strings_[0];
        while (!s.empty() && s.back() == ' ') s.pop_back();
        return s;
    }
    const std::string msg = what();
    auto q1 = msg.find('"');
    if (q1 != std::string::npos) {
        auto q2 = msg.find('"', q1 + 1);
        if (q2 != std::string::npos) {
            return msg.substr(q1 + 1, q2 - q1 - 1);
        }
    }
    return "";
}

FbError FbError::from_fb_exception(const Firebird::FbException& ex, const std::string& context) {
    return from_status(ex.getStatus(), context);
}

FbError FbError::from_status(Firebird::IStatus* st, const std::string& context) {
    std::vector<long> codes;
    std::vector<std::string> strs;
    parse_status_vector(st->getErrors(), codes, strs);
    long primary = codes.empty() ? 0 : codes.front();
    return FbError(primary, std::move(codes), std::move(strs), format_fb_status(st, context));
}

// ============================================================================
// FbConnection
// ============================================================================

FbConnection::~FbConnection() {
    disconnect();
}

FbConnection::FbConnection(FbConnection&& other) noexcept
    : att_(other.att_)
    , engine_version_(std::move(other.engine_version_))
    , engine_major_(other.engine_major_)
    , engine_minor_(other.engine_minor_)
    , default_lock_timeout_sec_(other.default_lock_timeout_sec_)
{
    other.att_ = nullptr;
    other.engine_major_ = 0;
    other.engine_minor_ = 0;
}

FbConnection& FbConnection::operator=(FbConnection&& other) noexcept {
    if (this != &other) {
        disconnect();
        att_ = other.att_;
        engine_version_ = std::move(other.engine_version_);
        engine_major_ = other.engine_major_;
        engine_minor_ = other.engine_minor_;
        default_lock_timeout_sec_ = other.default_lock_timeout_sec_;
        other.att_ = nullptr;
        other.engine_major_ = 0;
        other.engine_minor_ = 0;
    }
    return *this;
}

void FbConnection::connect(const NodeConfig& cfg, bool as_sysdba) {
    disconnect();

    auto& lib = FbLibrary::instance();
    if (!lib.is_loaded() && !cfg.fbclient_path.empty()) {
        lib.load(cfg.fbclient_path);
    }
    auto* master = lib.master();
    auto* util = lib.util();
    auto* prov = lib.dispatcher();

    Firebird::ThrowStatusWrapper st(master->getStatus());
    try {
        Firebird::IXpbBuilder* dpb = util->getXpbBuilder(&st, Firebird::IXpbBuilder::DPB, nullptr, 0);
        try {
            const std::string& usr = as_sysdba ? cfg.sysdba_user : cfg.user;
            std::string pwd = resolve_secret_value(as_sysdba ? cfg.sysdba_password : cfg.password);
            if (!usr.empty()) dpb->insertString(&st, isc_dpb_user_name, usr.c_str());
            if (!pwd.empty()) dpb->insertString(&st, isc_dpb_password, pwd.c_str());
            if (!cfg.charset.empty()) dpb->insertString(&st, isc_dpb_lc_ctype, cfg.charset.c_str());
#ifdef isc_dpb_utf8_filename
            dpb->insertTag(&st, isc_dpb_utf8_filename);
#endif
            if (!cfg.wire_crypt.empty() || !cfg.auth_client.empty()) {
                if (cfg.wire_crypt.find_first_of("\r\n") != std::string::npos ||
                    cfg.auth_client.find_first_of("\r\n") != std::string::npos) {
                    throw ConfigError("DPB config option wire_crypt/auth_client cannot contain CR or LF");
                }
                std::string conf;
                if (!cfg.wire_crypt.empty()) conf += "WireCrypt = " + cfg.wire_crypt + "\n";
                if (!cfg.auth_client.empty()) conf += "AuthClient = " + cfg.auth_client + "\n";
                dpb->insertString(&st, isc_dpb_config, conf.c_str());
            }

            att_ = prov->attachDatabase(&st, cfg.database.c_str(),
                                        dpb->getBufferLength(&st), dpb->getBuffer(&st));
            dpb->dispose();
        } catch (...) {
            dpb->dispose();
            throw;
        }
        st.dispose();
    } catch (const Firebird::FbException& ex) {
        FbError err = FbError::from_fb_exception(ex, "attachDatabase(" + cfg.database + ")");
        st.dispose();
        throw err;
    }

    query_engine_version();
}

void FbConnection::create_database(const std::string& db_path,
                                   const std::string& user,
                                   const std::string& password,
                                   const std::string& charset,
                                   int page_size)
{
    disconnect();

    auto& lib = FbLibrary::instance();
    auto* master = lib.master();
    auto* util = lib.util();
    auto* prov = lib.dispatcher();

    Firebird::ThrowStatusWrapper st(master->getStatus());
    try {
        Firebird::IXpbBuilder* dpb = util->getXpbBuilder(&st, Firebird::IXpbBuilder::DPB, nullptr, 0);
        try {
            std::string resolved_pwd = resolve_secret_value(password);
            if (!user.empty()) dpb->insertString(&st, isc_dpb_user_name, user.c_str());
            if (!resolved_pwd.empty()) dpb->insertString(&st, isc_dpb_password, resolved_pwd.c_str());
            if (!charset.empty()) {
                dpb->insertString(&st, isc_dpb_lc_ctype, charset.c_str());
                dpb->insertString(&st, isc_dpb_set_db_charset, charset.c_str());
            }
#ifdef isc_dpb_utf8_filename
            dpb->insertTag(&st, isc_dpb_utf8_filename);
#endif
            dpb->insertInt(&st, isc_dpb_page_size, page_size);
            dpb->insertInt(&st, isc_dpb_sql_dialect, 3);

            att_ = prov->createDatabase(&st, db_path.c_str(),
                                        dpb->getBufferLength(&st), dpb->getBuffer(&st));
            dpb->dispose();
        } catch (...) {
            dpb->dispose();
            throw;
        }
        st.dispose();
    } catch (const Firebird::FbException& ex) {
        FbError err = FbError::from_fb_exception(ex, "createDatabase(" + db_path + ")");
        st.dispose();
        throw err;
    }

    query_engine_version();
}

void FbConnection::drop_database() {
    if (!att_) throw std::runtime_error("drop_database: not connected");
    Firebird::ThrowStatusWrapper st(FbLibrary::instance().master()->getStatus());
    try {
        att_->dropDatabase(&st);
        att_ = nullptr;
        st.dispose();
    } catch (const Firebird::FbException& ex) {
        FbError err = FbError::from_fb_exception(ex, "drop_database");
        st.dispose();
        throw err;
    }
}

void FbConnection::disconnect() {
    if (!att_) return;
    auto* master = FbLibrary::instance().master();
    if (!master) {
        att_ = nullptr;
        engine_version_.clear();
        engine_major_ = 0;
        engine_minor_ = 0;
        return;
    }
    Firebird::CheckStatusWrapper st(master->getStatus());
    att_->detach(&st);
    if (st.hasData()) {
        att_->release();
    }
    st.dispose();
    att_ = nullptr;
    engine_version_.clear();
    engine_major_ = 0;
    engine_minor_ = 0;
}

void FbConnection::query_engine_version() {
    try {
        auto tx = start_transaction(true);
        auto stmt = prepare(*tx, "SELECT CAST(rdb$get_context('SYSTEM', 'ENGINE_VERSION') AS VARCHAR(32)) FROM rdb$database");
        auto rows = stmt->fetch_all_raw(*this, *tx);
        tx->commit();
        if (!rows.empty() && !rows[0].empty() && !rows[0][0].is_null()) {
            engine_version_ = rows[0][0].str_val;
            while (!engine_version_.empty() && engine_version_.back() == ' ') engine_version_.pop_back();
            int maj = 0, min = 0;
            if (std::sscanf(engine_version_.c_str(), "%d.%d", &maj, &min) >= 1) {
                engine_major_ = maj;
                engine_minor_ = min;
            }
        }
    } catch (...) {
        // Non-fatal fallback
    }
}

void FbConnection::set_session_context(const std::string& name, const std::string& value) {
    auto esc_sq = [](const std::string& s) {
        std::string out;
        out.reserve(s.size() + 4);
        for (char c : s) {
            if (c == '\'') out += "''";
            else out.push_back(c);
        }
        return out;
    };
    auto tx = start_transaction(true);
    std::string sql = "SELECT rdb$set_context('USER_SESSION', '" + esc_sq(name) + "', '" + esc_sq(value) + "') FROM rdb$database";
    auto stmt = prepare(*tx, sql);
    stmt->fetch_all_raw(*this, *tx);
    tx->commit();
}

void FbConnection::execute_immediate(const std::string& sql) {
    auto tx = start_transaction(false);
    execute_in_tx(*tx, sql);
    tx->commit();
}

void FbConnection::execute_in_tx(FbTransaction& tx, const std::string& sql) {
    if (!att_) throw std::runtime_error("Not connected to Firebird database");
    auto* master = FbLibrary::instance().master();
    Firebird::ThrowStatusWrapper st(master->getStatus());
    try {
        att_->execute(&st, tx.raw(), static_cast<unsigned>(sql.size()), sql.c_str(),
                      SQL_DIALECT_V6, nullptr, nullptr, nullptr, nullptr);
        st.dispose();
    } catch (const Firebird::FbException& ex) {
        FbError err = FbError::from_fb_exception(ex, "execute_in_tx(" + safe_sql_context(sql) + ")");
        st.dispose();
        throw err;
    }
}

std::unique_ptr<FbTransaction> FbConnection::start_transaction(bool read_only, bool wait, int lock_timeout_sec) {
    if (!att_) throw std::runtime_error("Not connected to Firebird database");
    int eff_timeout = (lock_timeout_sec < 0) ? default_lock_timeout_sec_ : lock_timeout_sec;
    return std::make_unique<FbTransaction>(att_, read_only, wait, eff_timeout);
}

std::unique_ptr<FbTransaction> FbConnection::start_snapshot() {
    if (!att_) throw std::runtime_error("start_snapshot: not connected");
    return std::make_unique<FbTransaction>(att_, true, true, default_lock_timeout_sec_, true);
}

std::unique_ptr<FbTransaction> FbConnection::start_snapshot_nowait() {
    if (!att_) throw std::runtime_error("start_snapshot_nowait: not connected");
    return std::make_unique<FbTransaction>(att_, false, false, 0, true);
}

std::unique_ptr<FbStatement> FbConnection::prepare(FbTransaction& tx, const std::string& sql) {
    if (!att_) throw std::runtime_error("Not connected to Firebird database");
    return std::make_unique<FbStatement>(att_, tx.raw(), sql);
}

// ============================================================================
// FbTransaction
// ============================================================================

FbTransaction::FbTransaction(Firebird::IAttachment* att, bool read_only, bool wait, int lock_timeout_sec, bool snapshot) {
    auto* master = FbLibrary::instance().master();
    auto* util = FbLibrary::instance().util();
    Firebird::ThrowStatusWrapper st(master->getStatus());
    try {
        Firebird::IXpbBuilder* tpb = util->getXpbBuilder(&st, Firebird::IXpbBuilder::TPB, nullptr, 0);
        try {
            tpb->insertTag(&st, read_only ? isc_tpb_read : isc_tpb_write);
            if (snapshot) {
                tpb->insertTag(&st, isc_tpb_concurrency);
            } else {
                tpb->insertTag(&st, isc_tpb_read_committed);
                tpb->insertTag(&st, isc_tpb_rec_version);
            }
            tpb->insertTag(&st, wait ? isc_tpb_wait : isc_tpb_nowait);
#ifdef isc_tpb_lock_timeout
            if (wait && lock_timeout_sec > 0) {
                tpb->insertInt(&st, isc_tpb_lock_timeout, lock_timeout_sec);
            }
#endif
            tx_ = att->startTransaction(&st, tpb->getBufferLength(&st), tpb->getBuffer(&st));
            tpb->dispose();
        } catch (...) {
            tpb->dispose();
            throw;
        }
        st.dispose();
    } catch (const Firebird::FbException& ex) {
        FbError err = FbError::from_fb_exception(ex, "startTransaction");
        st.dispose();
        throw err;
    }
}

FbTransaction::~FbTransaction() {
    if (tx_ && !finished_) {
        auto* master = FbLibrary::instance().master();
        if (master) {
            Firebird::CheckStatusWrapper st(master->getStatus());
            tx_->rollback(&st);
            if (st.hasData()) {
                tx_->release();
            }
            st.dispose();
        }
        tx_ = nullptr;
        finished_ = true;
    }
}

void FbTransaction::commit() {
    if (!tx_ || finished_) return;
    auto* master = FbLibrary::instance().master();
    Firebird::ThrowStatusWrapper st(master->getStatus());
    try {
        tx_->commit(&st);
        tx_ = nullptr;
        finished_ = true;
        st.dispose();
    } catch (const Firebird::FbException& ex) {
        FbError err = FbError::from_fb_exception(ex, "commit");
        st.dispose();
        throw err;
    }
}

void FbTransaction::rollback() {
    if (!tx_ || finished_) return;
    auto* master = FbLibrary::instance().master();
    Firebird::CheckStatusWrapper st(master->getStatus());
    tx_->rollback(&st);
    if (st.hasData()) {
        tx_->release();
    }
    st.dispose();
    tx_ = nullptr;
    finished_ = true;
}

// ============================================================================
// FbStatement
// ============================================================================

FbStatement::FbStatement(Firebird::IAttachment* att, Firebird::ITransaction* tx, const std::string& sql) {
    auto* master = FbLibrary::instance().master();
    Firebird::ThrowStatusWrapper st(master->getStatus());
    try {
        stmt_ = att->prepare(&st, tx, static_cast<unsigned>(sql.size()), sql.c_str(),
                             SQL_DIALECT_V6, Firebird::IStatement::PREPARE_PREFETCH_METADATA);
        st.dispose();
    } catch (const Firebird::FbException& ex) {
        FbError err = FbError::from_fb_exception(ex, "prepare(" + safe_sql_context(sql) + ")");
        st.dispose();
        throw err;
    }
}

FbStatement::~FbStatement() {
    auto* master = FbLibrary::instance().master();
    if (!master) {
        in_meta_ = nullptr;
        out_meta_ = nullptr;
        stmt_ = nullptr;
        return;
    }
    Firebird::CheckStatusWrapper st(master->getStatus());
    if (in_meta_) { in_meta_->release(); in_meta_ = nullptr; }
    if (out_meta_) { out_meta_->release(); out_meta_ = nullptr; }
    if (stmt_) {
        stmt_->free(&st);
        if (st.hasData()) stmt_->release();
        stmt_ = nullptr;
    }
    st.dispose();
}

Firebird::IMessageMetadata* FbStatement::input_meta() {
    if (!in_meta_) {
        auto* master = FbLibrary::instance().master();
        Firebird::ThrowStatusWrapper st(master->getStatus());
        try {
            in_meta_ = stmt_->getInputMetadata(&st);
            st.dispose();
        } catch (const Firebird::FbException& ex) {
            FbError err = FbError::from_fb_exception(ex, "getInputMetadata");
            st.dispose();
            throw err;
        }
    }
    return in_meta_;
}

Firebird::IMessageMetadata* FbStatement::output_meta() {
    if (!out_meta_) {
        auto* master = FbLibrary::instance().master();
        Firebird::ThrowStatusWrapper st(master->getStatus());
        try {
            out_meta_ = stmt_->getOutputMetadata(&st);
            st.dispose();
        } catch (const Firebird::FbException& ex) {
            FbError err = FbError::from_fb_exception(ex, "getOutputMetadata");
            st.dispose();
            throw err;
        }
    }
    return out_meta_;
}

void FbStatement::execute(FbTransaction& tx, const unsigned char* in_buf) {
    auto* master = FbLibrary::instance().master();
    Firebird::ThrowStatusWrapper st(master->getStatus());
    try {
        Firebird::IMessageMetadata* im = in_buf ? input_meta() : nullptr;
        stmt_->execute(&st, tx.raw(), im, const_cast<unsigned char*>(in_buf), nullptr, nullptr);
        st.dispose();
    } catch (const Firebird::FbException& ex) {
        FbError err = FbError::from_fb_exception(ex, "execute");
        st.dispose();
        throw err;
    }
}

uint64_t FbStatement::affected_records() {
    auto* master = FbLibrary::instance().master();
    Firebird::ThrowStatusWrapper st(master->getStatus());
    try {
        ISC_UINT64 n = stmt_->getAffectedRecords(&st);
        st.dispose();
        return static_cast<uint64_t>(n);
    } catch (const Firebird::FbException& ex) {
        FbError err = FbError::from_fb_exception(ex, "getAffectedRecords");
        st.dispose();
        throw err;
    }
}

void FbStatement::for_each_row(FbConnection& conn, FbTransaction& tx, const unsigned char* in_buf,
                               const std::function<void(std::vector<ColumnValue>&)>& fn) {
    for_each_row_while(conn, tx, in_buf, [&](std::vector<ColumnValue>& row) { fn(row); return true; });
}

void FbStatement::for_each_row_while(FbConnection& conn, FbTransaction& tx, const unsigned char* in_buf,
                                     const std::function<bool(std::vector<ColumnValue>&)>& fn) {
    auto* master = FbLibrary::instance().master();
    auto* util = FbLibrary::instance().util();
    Firebird::ThrowStatusWrapper st(master->getStatus());

    Firebird::IResultSet* rs = nullptr;
    try {
        Firebird::IMessageMetadata* im = in_buf ? input_meta() : nullptr;
        Firebird::IMessageMetadata* om = output_meta();
        const unsigned col_count = om->getCount(&st);
        std::vector<unsigned char> out_buf(std::max<unsigned>(om->getMessageLength(&st), 1u), 0);

        rs = stmt_->openCursor(&st, tx.raw(), im, const_cast<unsigned char*>(in_buf), om, 0);
        while (rs->fetchNext(&st, out_buf.data()) == Firebird::IStatus::RESULT_OK) {
            std::vector<ColumnValue> values;
            values.reserve(col_count);
            for (unsigned i = 0; i < col_count; ++i) {
                values.push_back(read_message_value(util, &st, conn.raw(), tx.raw(), om, out_buf.data(), i));
            }
            if (!fn(values)) break;
            std::fill(out_buf.begin(), out_buf.end(), static_cast<unsigned char>(0));
        }
        rs->close(&st);
        rs = nullptr;
        st.dispose();
    } catch (const Firebird::FbException& ex) {
        if (rs) rs->release();
        FbError err = FbError::from_fb_exception(ex, "fetch_all");
        st.dispose();
        throw err;
    } catch (...) {
        if (rs) rs->release();
        st.dispose();
        throw;
    }
}

std::vector<RowData> FbStatement::fetch_all(FbConnection& conn, FbTransaction& tx, const unsigned char* in_buf) {
    std::vector<std::string> col_names;
    {
        Firebird::ThrowStatusWrapper st(FbLibrary::instance().master()->getStatus());
        try {
            Firebird::IMessageMetadata* om = output_meta();
            const unsigned col_count = om->getCount(&st);
            col_names.reserve(col_count);
            for (unsigned i = 0; i < col_count; ++i) {
                const char* fn = om->getAlias(&st, i);
                if (!fn || !*fn) fn = om->getField(&st, i);
                std::string s = fn ? fn : "";
                while (!s.empty() && s.back() == ' ') s.pop_back();
                col_names.push_back(std::move(s));
            }
            st.dispose();
        } catch (const Firebird::FbException& ex) {
            FbError err = FbError::from_fb_exception(ex, "fetch_all");
            st.dispose();
            throw err;
        } catch (...) {
            st.dispose();
            throw;
        }
    }
    std::vector<RowData> rows;
    for_each_row(conn, tx, in_buf, [&](std::vector<ColumnValue>& values) {
        rows.push_back(RowData{col_names, std::move(values)});
    });
    return rows;
}
std::vector<std::vector<ColumnValue>> FbStatement::fetch_all_raw(FbConnection& conn, FbTransaction& tx, const unsigned char* in_buf) {
    auto full = fetch_all(conn, tx, in_buf);
    std::vector<std::vector<ColumnValue>> out;
    out.reserve(full.size());
    for (auto& r : full) out.push_back(std::move(r.values));
    return out;
}

Firebird::IBatch* FbStatement::create_batch(bool multi_error, bool record_counts) {
    auto* master = FbLibrary::instance().master();
    auto* util = FbLibrary::instance().util();
    Firebird::ThrowStatusWrapper st(master->getStatus());
    try {
        Firebird::IXpbBuilder* pb = util->getXpbBuilder(&st, Firebird::IXpbBuilder::BATCH, nullptr, 0);
        Firebird::IBatch* batch = nullptr;
        try {
            if (multi_error) pb->insertInt(&st, Firebird::IBatch::TAG_MULTIERROR, 1);
            if (record_counts) pb->insertInt(&st, Firebird::IBatch::TAG_RECORD_COUNTS, 1);
            batch = stmt_->createBatch(&st, input_meta(), pb->getBufferLength(&st), pb->getBuffer(&st));
            pb->dispose();
        } catch (...) {
            pb->dispose();
            throw;
        }
        st.dispose();
        return batch;
    } catch (const Firebird::FbException& ex) {
        FbError err = FbError::from_fb_exception(ex, "createBatch");
        st.dispose();
        throw err;
    }
}

// ============================================================================
// FbEventWatcher
// ============================================================================

struct FbEventWatcher::CallbackImpl : public Firebird::IEventCallbackImpl<CallbackImpl, Firebird::CheckStatusWrapper> {
    explicit CallbackImpl(FbEventWatcher* owner) : owner_(owner), ref_count_(1) {}

    void eventCallbackFunction(unsigned length, const unsigned char* events) override {
        std::lock_guard<std::mutex> lk(owner_->mu_);
        // cancel() may call back with no data
        if (!events || length != owner_->epb_.size()) return;
        // Keep the delivered counts: the next queEvents then fires only on new posts. See rearm().
        std::memcpy(owner_->epb_.data(), events, length);
        owner_->notified_ = true;
        owner_->cv_.notify_all();
    }

    void addRef() override { ++ref_count_; }
    int release() override {
        int r = --ref_count_;
        if (r == 0) delete this;
        return r;
    }

private:
    FbEventWatcher* owner_;
    std::atomic<int> ref_count_;
};

FbEventWatcher::FbEventWatcher(FbConnection& conn, const std::string& event_name)
    : conn_(conn), event_name_(event_name)
{
    // Build EPB: version=1, len(1 byte), event_name bytes, 4-byte count (0)
    epb_.push_back(1);
    unsigned char len = static_cast<unsigned char>(std::min<size_t>(255, event_name_.size()));
    epb_.push_back(len);
    epb_.insert(epb_.end(), event_name_.begin(), event_name_.begin() + len);
    epb_.insert(epb_.end(), 4, 0);
}

FbEventWatcher::~FbEventWatcher() {
    stop();
}

bool FbEventWatcher::start() {
    if (!conn_.is_connected()) return false;
    try {
        std::vector<unsigned char> counts;
        {
            std::lock_guard<std::mutex> lk(mu_);
            notified_ = false;
            counts = epb_; // the callback rewrites epb_, possibly while queEvents is still reading
        }
        auto* master = FbLibrary::instance().master();
        Firebird::ThrowStatusWrapper st(master->getStatus());
        if (!callback_) callback_ = new CallbackImpl(this);
        Firebird::IEvents* ev = conn_.raw()->queEvents(&st, callback_, static_cast<unsigned>(counts.size()), counts.data());
        st.dispose();
        {
            std::lock_guard<std::mutex> lk(mu_);
            events_ = ev;
        }
        return ev != nullptr;
    } catch (...) {
        return false;
    }
}

bool FbEventWatcher::rearm() {
    if (!was_notified()) return true;
    stop();
    return start();
}

void FbEventWatcher::stop() {
    Firebird::IEvents* ev = nullptr;
    CallbackImpl* cb = nullptr;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ev = events_;
        events_ = nullptr;
        cb = callback_;
        callback_ = nullptr;
    }
    if (ev) {
        auto* master = FbLibrary::instance().master();
        if (master) {
            Firebird::CheckStatusWrapper st(master->getStatus());
            ev->cancel(&st);
            if (st.hasData()) ev->release();
            st.dispose();
        }
    }
    if (cb) {
        cb->release();
    }
}

std::string pair_charset(const NodeConfig& src_cfg, const NodeConfig& dst_cfg) {
    const std::string a = upper_copy(src_cfg.charset), b = upper_copy(dst_cfg.charset);
    return !a.empty() && !b.empty() && a != "NONE" && b != "NONE" && a != b ? "UTF8" : a;
}

void connect_pair_normalized(const NodeConfig& src_cfg,
                             const NodeConfig& dst_cfg,
                             FbConnection& src,
                             FbConnection& dst)
{
    NodeConfig src_eff = src_cfg;
    NodeConfig dst_eff = dst_cfg;
    if (pair_charset(src_cfg, dst_cfg) == "UTF8") src_eff.charset = dst_eff.charset = "UTF8";
    src.connect(src_eff, false);
    dst.connect(dst_eff, false);
    src.set_session_context("PETRELMESH_ACTIVE", "1");
    dst.set_session_context("PETRELMESH_ACTIVE", "1");
}

} // namespace petrelmesh
