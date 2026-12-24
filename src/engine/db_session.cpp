#include "engine/db_session.hpp"
#include "fb/fb_library.hpp"
#include "fb/fb_values.hpp"
#include "core/messages.hpp"

#include <algorithm>
#include <stdexcept>

namespace petrelmesh {

namespace {

constexpr size_t kBatchBytes = 8 * 1024 * 1024; // the engine accepts 16 MB per batch by default

template <typename F>
void with_status(const std::string& what, F f) {
    Firebird::ThrowStatusWrapper st(FbLibrary::instance().master()->getStatus());
    try {
        f(st);
        st.dispose();
    } catch (const Firebird::FbException& ex) {
        FbError err = FbError::from_fb_exception(ex, what);
        st.dispose();
        throw err;
    } catch (...) {
        st.dispose();
        throw;
    }
}

std::string summary(const std::string& sql) { return sql.substr(0, 60); }

} // namespace

void DbSession::disconnect() {
    rollback();
    statements_.clear();
    conn_.disconnect();
}

void DbSession::commit() {
    if (!tx_) return;
    tx_->commit(); // on failure the transaction stays, for rollback()
    tx_.reset();
}

void DbSession::rollback() noexcept {
    try {
        if (tx_) tx_->rollback();
    } catch (...) {
        // the connection is gone and the transaction with it
    }
    tx_.reset();
}

FbStatement& DbSession::prepared(const std::string& sql) {
    if (!tx_) throw std::runtime_error(msg("No transaction for: {}", summary(sql)));
    auto& slot = statements_[sql];
    if (!slot) {
        try {
            slot = conn_.prepare(*tx_, sql);
        } catch (...) {
            statements_.erase(sql);
            throw;
        }
    }
    return *slot;
}

void DbSession::for_each(const std::string& sql, const Params& params, const std::function<bool(Row&)>& fn) {
    FbStatement& stmt = prepared(sql);
    std::vector<unsigned char> in;
    bool cursor = false, returns = false;
    with_status(summary(sql), [&](Firebird::ThrowStatusWrapper& st) {
        auto* util = FbLibrary::instance().util();
        in.assign(std::max<unsigned>(stmt.input_meta()->getMessageLength(&st), 1u), 0);
        for (unsigned i = 0; i < params.size(); ++i) {
            write_param_from_string(util, &st, stmt.input_meta(), in.data(), i, params[i].text, params[i].null);
        }
        cursor = (stmt.raw()->getFlags(&st) & Firebird::IStatement::FLAG_HAS_CURSOR) != 0;
        returns = stmt.output_meta()->getCount(&st) > 0;
    });
    if (cursor) {
        stmt.for_each_row_while(conn_, *tx_, in.data(), fn);
        return;
    }
    if (!returns) {
        stmt.execute(*tx_, in.data());
        return;
    }
    Row row;
    with_status(summary(sql), [&](Firebird::ThrowStatusWrapper& st) {
        auto* meta = stmt.output_meta();
        std::vector<unsigned char> out(std::max<unsigned>(meta->getMessageLength(&st), 1u), 0);
        stmt.raw()->execute(&st, tx_->raw(), stmt.input_meta(), in.data(), meta, out.data());
        for (unsigned i = 0; i < meta->getCount(&st); ++i) {
            row.push_back(read_message_value(FbLibrary::instance().util(), &st, conn_.raw(), tx_->raw(), meta, out.data(), i));
        }
    });
    fn(row);
}

std::vector<Row> DbSession::query(const std::string& sql, const Params& params) {
    std::vector<Row> rows;
    for_each(sql, params, [&](Row& r) { rows.push_back(std::move(r)); return true; });
    return rows;
}

std::vector<DbSession::Failure> DbSession::run_many(
    const std::string& sql, size_t count, const std::function<bool(size_t)>& batchable,
    const std::function<void(Firebird::ThrowStatusWrapper&, Firebird::IMessageMetadata*, unsigned char*, size_t)>& bind) {
    std::vector<Failure> failed;
    if (count == 0) return failed;
    FbStatement* ready = nullptr;
    try {
        ready = &prepared(sql);
    } catch (const FbError& ex) {
        if (!ex.is_permission_error()) throw;
        for (size_t i = 0; i < count; ++i) failed.push_back({i, ex}); // only this table has to wait
        return failed;
    }
    FbStatement& stmt = *ready;
    auto* meta = stmt.input_meta();
    unsigned length = 0;
    with_status(summary(sql), [&](Firebird::ThrowStatusWrapper& st) { length = std::max<unsigned>(meta->getMessageLength(&st), 1u); });
    std::vector<unsigned char> msg(length);

    auto bind_one = [&](size_t i) { // false when the values themselves do not fit
        try {
            with_status(summary(sql), [&](Firebird::ThrowStatusWrapper& st) {
                std::fill(msg.begin(), msg.end(), static_cast<unsigned char>(0));
                bind(st, meta, msg.data(), i);
            });
            return true;
        } catch (const FbError& ex) {
            if (ex.is_network_error()) throw;
            failed.push_back({i, ex});
        } catch (const std::exception& ex) {
            failed.push_back({i, FbError(0, {}, {}, ex.what())});
        }
        return false;
    };

    std::vector<size_t> batch, single;
    const bool can = batches_ && conn_.engine_major() >= 4 && FbLibrary::instance().client_major() >= 4 && count > 1;
    for (size_t i = 0; i < count; ++i) (can && batchable(i) ? batch : single).push_back(i);

    const size_t per_batch = std::max<size_t>(1, kBatchBytes / length);
    for (size_t from = 0; from < batch.size(); from += per_batch) {
        Firebird::IBatch* b = stmt.create_batch(true, true);
        std::vector<size_t> sent;
        try {
            for (size_t j = from; j < std::min(batch.size(), from + per_batch); ++j) {
                if (!bind_one(batch[j])) continue;
                with_status(summary(sql), [&](Firebird::ThrowStatusWrapper& st) { b->add(&st, 1, msg.data()); });
                sent.push_back(batch[j]);
            }
            if (!sent.empty()) {
                with_status(summary(sql), [&](Firebird::ThrowStatusWrapper& st) {
                    auto* state = b->execute(&st, tx_->raw());
                    for (unsigned i = 0; i < state->getSize(&st); ++i) {
                        if (state->getState(&st, i) != Firebird::IBatchCompletionState::EXECUTE_FAILED) continue;
                        std::optional<FbError> err;
                        Firebird::IStatus* detail = FbLibrary::instance().master()->getStatus();
                        try {
                            state->getStatus(&st, detail, i);
                            err = FbError::from_status(detail, summary(sql));
                        } catch (const Firebird::FbException&) {
                            st.init();
                        }
                        detail->dispose();
                        // Only the first errors of a batch come with their details. The others are repeated one by one,
                        // because what to do depends on the error.
                        if (err && err->code() != 0) failed.push_back({sent[i], *err});
                        else single.push_back(sent[i]);
                    }
                    state->dispose();
                });
            }
            with_status(summary(sql), [&](Firebird::ThrowStatusWrapper& st) { b->close(&st); });
        } catch (...) {
            b->release();
            throw;
        }
    }
    for (size_t i : single) {
        if (!bind_one(i)) continue;
        try {
            stmt.execute(*tx_, msg.data());
        } catch (const FbError& ex) {
            if (ex.is_network_error()) throw;
            failed.push_back({i, ex});
        }
    }
    return failed;
}

std::vector<DbSession::Failure> DbSession::execute_many(const std::string& sql, const std::vector<Params>& items) {
    return run_many(sql, items.size(), [](size_t) { return true; },
        [&](Firebird::ThrowStatusWrapper& st, Firebird::IMessageMetadata* meta, unsigned char* msg, size_t i) {
            for (unsigned p = 0; p < items[i].size(); ++p) {
                write_param_from_string(FbLibrary::instance().util(), &st, meta, msg, p, items[i][p].text, items[i][p].null);
            }
        });
}

std::vector<DbSession::Failure> DbSession::write_rows(const std::string& sql, const std::vector<const Row*>& rows) {
    auto no_blobs = [&](size_t i) {
        return std::none_of(rows[i]->begin(), rows[i]->end(), [](const ColumnValue& v) { return v.kind == ColumnValue::Kind::Blob; });
    };
    return run_many(sql, rows.size(), no_blobs,
        [&](Firebird::ThrowStatusWrapper& st, Firebird::IMessageMetadata* meta, unsigned char* msg, size_t i) {
            for (unsigned p = 0; p < rows[i]->size(); ++p) {
                write_message_value(FbLibrary::instance().util(), &st, conn_.raw(), tx_->raw(), meta, msg, p, (*rows[i])[p]);
            }
        });
}

} // namespace petrelmesh
