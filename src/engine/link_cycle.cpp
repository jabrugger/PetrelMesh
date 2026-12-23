#include "engine/link_cycle.hpp"
#include "core/json.hpp"
#include "core/logger.hpp"
#include "engine/row_json.hpp"
#include "fb/fb_values.hpp"
#include "schema/control_schema.hpp"
#include "schema/sql_name.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <thread>

namespace petrelmesh {

namespace {

constexpr int kMaxPasses = 25;
constexpr size_t kRowsPerWrite = 500;
constexpr size_t kBytesPerWrite = 16 * 1024 * 1024;
constexpr size_t kMaxOwedPerCycle = 500;
constexpr int kAttemptsBeforeKeepingParent = 4;

const char* const kPending = "CASE WHEN EXISTS (SELECT 1 FROM REPL_CAPTURE C WHERE C.T = V.T AND C.K = V.K) THEN 1 ELSE 0 END";

// Compares versions and takes the version rows of the winners, always in the same order.
// WIN: 1 apply, 0 already known or older, 2 there is a local edit without a version yet.
// FORCED: 1 the source wins whatever the versions say, 2 also when they are the same.
// LOST_*: the edit made here that the incoming one did not know about.
// When the source imposes a version that is not newer than the one there is, the row gets a greater one in the name of
// the source (SRC): the nodes further on may have received the edit that is being undone, and would keep it.
const char* const kMergeSql = R"sql(
EXECUTE BLOCK (SRC BIGINT = ?) AS
DECLARE T SMALLINT; DECLARE K TYPE OF COLUMN REPL_VERSION.K; DECLARE V BIGINT; DECLARE N BIGINT; DECLARE BV BIGINT;
DECLARE BN BIGINT; DECLARE F SMALLINT; DECLARE W SMALLINT; DECLARE CV BIGINT; DECLARE CN BIGINT; DECLARE ME BIGINT;
BEGIN
  SELECT NODE FROM REPL_NODE WHERE ID = 1 INTO ME;
  FOR SELECT I.T, I.K, I.VER, I.NODE, I.BASE_VER, I.BASE_NODE, I.FORCED FROM REPL_IN I ORDER BY I.T, I.K
    INTO T, K, V, N, BV, BN, F DO
  BEGIN
    CV = NULL; CN = NULL;
    IF (EXISTS (SELECT 1 FROM REPL_CAPTURE C WHERE C.T = :T AND C.K = :K)) THEN W = 2;
    ELSE
    BEGIN
      UPDATE REPL_VERSION SET
          VER = IIF(VER < :V OR (VER = :V AND NODE > :N), :V, VER + 4096),
          NODE = IIF(VER < :V OR (VER = :V AND NODE > :N), :N, :SRC),
          SEAL = NULL, BASE_VER = :BV, BASE_NODE = :BN
        WHERE T = :T AND K = :K
          AND (VER < :V OR (VER = :V AND NODE > :N) OR (:F = 1 AND (VER <> :V OR NODE <> :N)) OR :F = 2)
        RETURNING OLD.VER, OLD.NODE INTO CV, CN;
      IF (ROW_COUNT = 1) THEN W = 1;
      ELSE IF (EXISTS (SELECT 1 FROM REPL_VERSION WHERE T = :T AND K = :K)) THEN W = 0;
      ELSE
      BEGIN
        INSERT INTO REPL_VERSION (T, K, VER, NODE, SEAL, BASE_VER, BASE_NODE) VALUES (:T, :K, :V, :N, NULL, :BV, :BN);
        W = 1;
      END
    END
    IF (CV IS NOT NULL AND (CN <> ME OR N = ME OR CV < BV OR (CV = BV AND CN >= BN))) THEN CV = NULL;
    UPDATE REPL_IN SET WIN = :W, LOST_VER = :CV, LOST_NODE = :CN WHERE T = :T AND K = :K;
  END
END)sql";

Params as_params(const std::vector<std::string>& values) { return Params(values.begin(), values.end()); }

size_t weight(const Row& row) {
    size_t n = 0;
    for (const auto& v : row) n += 32 + v.str_val.size() + v.bytes_val.size();
    return n;
}

int64_t retry_delay_ms(int attempts, bool error) {
    if (!error) return std::min<int64_t>(200LL * (attempts + 1), 5000);
    return std::min<int64_t>(2000LL << std::min(attempts, 9), 600000);
}

// For writes to our own tables, which cannot fail for one row only.
void must(const std::vector<DbSession::Failure>& failed) {
    if (!failed.empty()) throw failed[0].error;
}

} // namespace

// What survives from one attempt to the next. An attempt that finds a problem is undone completely and repeated
// knowing about it, so that what is committed is always consistent.
struct LinkCycle::Pass {
    std::set<size_t> held;     // items left for later
    std::set<size_t> reinsert; // rows that exchange a unique value among them
    std::set<size_t> keep;     // deletions that the target refuses for good: it keeps the row
    int depth = 0;             // parents of parents
    bool caught_up = false;
};

CycleResult LinkCycle::run() {
    dst_.begin_write(5);
    Cursor cursor = load_cursor(dst_, link_.id);
    std::vector<Item> items;
    add_owed(items, cursor);
    dst_.commit();

    src_.begin_read();
    lookup(items);
    const Head head = read_head(src_);
    source_node_ = head.node;
    CycleResult res;
    res.again = !src_.query("SELECT 1 FROM REPL_ACK WHERE LINK = ? AND AGAIN = 1", {link_.id}).empty();
    bool caught_up = true;
    const bool advance = head.seal > cursor.seal;
    if (advance) {
        const std::string sql = std::string("SELECT V.T, V.K, V.VER, V.NODE, V.BASE_VER, V.BASE_NODE, V.SEAL, ") + kPending +
                                " FROM REPL_VERSION V WHERE V.SEAL > ? AND V.SEAL <= ? ORDER BY V.SEAL";
        std::set<std::pair<size_t, std::string>> have;
        for (const auto& i : items) have.insert({i.table, i.key});
        int64_t upto = cursor.seal;
        size_t taken = 0;
        src_.for_each(sql, {cursor.seal, head.seal}, [&](Row& r) {
            const int64_t seal = r[6].int_val;
            if (taken >= static_cast<size_t>(link_.batch_size) && seal > upto) { // whole batches of the source only
                caught_up = false;
                return false;
            }
            upto = seal;
            const auto t = plan_.by_source.find(static_cast<int>(r[0].int_val));
            if (t == plan_.by_source.end()) return true;
            ++taken;
            if (!have.insert({t->second, r[1].str_val}).second) return true;
            Item i;
            i.table = t->second;
            i.key = std::move(r[1].str_val);
            i.version = {r[2].int_val, r[3].int_val};
            i.base = {r[4].int_val, r[5].int_val};
            i.pending = r[7].int_val != 0;
            items.push_back(std::move(i));
            return true;
        });
        cursor.seal = caught_up ? head.seal : upto;
        cursor.seen = head.seal;
        cursor.stamp = head.stamp;
    }
    const int64_t searched = add_local_edits_of_one_way_tables(items);

    if (!items.empty() || advance) {
        const bool again = res.again;
        res = apply(items, cursor, advance, caught_up);
        res.again = again;
    }
    local_edits_seen_ = searched;
    src_.rollback();
    // It is repeated from time to time even without news: the source stops waiting for a target that keeps silent.
    if (acknowledged_ != cursor.seal || std::chrono::steady_clock::now() - acknowledged_at_ > std::chrono::minutes(10)) acknowledge(cursor);
    res.cursor = cursor;
    res.head = head;
    res.worked = !items.empty() || !caught_up;
    return res;
}

// Tells the source how far this target got. If it is lost, the next one repeats it.
void LinkCycle::acknowledge(const Cursor& cursor) {
    try {
        src_.begin_write(5);
        src_.execute("MERGE INTO REPL_ACK A USING (SELECT CAST(? AS VARCHAR(64) CHARACTER SET UTF8) LINK, CAST(? AS BIGINT) SEAL,"
                     " CAST(? AS BIGINT) SEEN, CAST(? AS INTEGER) SYNC_NO, CAST(? AS BIGINT) AT_MS FROM RDB$DATABASE) I ON A.LINK = I.LINK"
                     " WHEN MATCHED AND A.SYNC_NO = I.SYNC_NO THEN UPDATE SET SEAL = I.SEAL, SEEN = I.SEEN, AT_MS = I.AT_MS"
                     " WHEN NOT MATCHED THEN INSERT (LINK, SEAL, SEEN, SYNC_NO, AGAIN, AT_MS) VALUES (I.LINK, I.SEAL, I.SEEN, I.SYNC_NO, 0, I.AT_MS)",
                     {link_.id, cursor.seal, cursor.seen, cursor.sync_no, utc_now_ms()});
        src_.commit();
        acknowledged_ = cursor.seal;
        acknowledged_at_ = std::chrono::steady_clock::now();
    } catch (const FbError& ex) {
        src_.rollback();
        if (!ex.is_transient_lock_error()) throw;
    }
}

CycleResult LinkCycle::bring(const std::vector<SourceKey>& keys) {
    dst_.begin_write(5);
    const Cursor cursor = load_cursor(dst_, link_.id);
    dst_.commit();
    std::vector<Item> items;
    for (const auto& k : keys) {
        Item i;
        i.table = k.table;
        i.key = k.key;
        i.different = true;
        items.push_back(std::move(i));
    }
    src_.begin_read();
    source_node_ = read_head(src_).node;
    lookup(items);
    CycleResult res = apply(items, cursor, false, true);
    src_.rollback();
    return res;
}

void LinkCycle::retry_denied() {
    dst_.begin_write(5);
    dst_.execute("UPDATE REPL_OWED SET NEXT_MS = 0 WHERE L = (SELECT L FROM REPL_CURSOR WHERE LINK = ?) AND ERROR_CODE = ?",
                 {link_.id, static_cast<int64_t>(isc_no_priv)});
    dst_.commit();
}

void LinkCycle::add_owed(std::vector<Item>& items, const Cursor& cursor) {
    // Only those of the tables that travel now, or the others would take their place for ever.
    std::string tables;
    for (const auto& [number, position] : plan_.by_source) tables += (tables.empty() ? "" : ", ") + std::to_string(number);
    if (tables.empty()) return;
    dst_.for_each("SELECT FIRST (CAST(? AS INTEGER)) T, K, ATTEMPTS FROM REPL_OWED WHERE L = ? AND NEXT_MS <= ? AND T IN (" + tables + ") ORDER BY NEXT_MS",
                  {static_cast<int64_t>(kMaxOwedPerCycle), cursor.number, utc_now_ms()}, [&](Row& r) {
        const auto t = plan_.by_source.find(static_cast<int>(r[0].int_val));
        if (t == plan_.by_source.end()) return true;
        Item i;
        i.table = t->second;
        i.key = std::move(r[1].str_val);
        i.attempts = static_cast<int>(r[2].int_val);
        i.owed = true;
        items.push_back(std::move(i));
        return true;
    });
}

// Fills in the versions of items known only by their key. A row that was never edited since the installation has none:
// it travels with version zero, which only reaches a target that knows nothing about it.
void LinkCycle::lookup(std::vector<Item>& items) {
    constexpr size_t kKeys = 15;
    const std::string sql = std::string("SELECT V.K, V.VER, V.NODE, V.BASE_VER, V.BASE_NODE, ") + kPending + " FROM REPL_VERSION V WHERE " + pairs_condition("V.", kKeys);
    std::map<size_t, std::vector<size_t>> by_table;
    for (size_t i = 0; i < items.size(); ++i) by_table[items[i].table].push_back(i);
    for (const auto& [t, list] : by_table) {
        for (size_t from = 0; from < list.size(); from += kKeys) {
            std::map<std::string, size_t> where;
            Params params;
            for (size_t j = 0; j < kKeys; ++j) {
                const size_t i = list[std::min(from + j, list.size() - 1)];
                where[items[i].key] = i;
                params.emplace_back(plan_.tables[t].source_number);
                params.emplace_back(items[i].key);
            }
            src_.for_each(sql, params, [&](Row& r) {
                const auto it = where.find(r[0].str_val);
                if (it == where.end()) return true;
                Item& i = items[it->second];
                i.version = {r[1].int_val, r[2].int_val};
                i.base = {r[3].int_val, r[4].int_val};
                i.pending = r[5].int_val != 0;
                return true;
            });
        }
    }
}

std::string LinkCycle::source_key(const TablePlan& t, const std::string& target_key) {
    if (t.same_key) return target_key;
    const auto rows = src_.query(t.to_source_key_sql, as_params(RowKey::split(target_key)));
    return rows.at(0).at(0).str_val;
}

// The target of a one_way table must not edit it. If it does, the row is brought again from the source.
int64_t LinkCycle::add_local_edits_of_one_way_tables(std::vector<Item>& items) {
    if (std::none_of(plan_.tables.begin(), plan_.tables.end(), [](const TablePlan& t) { return t.policy == ConflictPolicy::OneWay; })) return 0;
    std::vector<Item> found;
    dst_.begin_read();
    const Head own = read_head(dst_);
    if (own.seal > local_edits_seen_) {
        dst_.for_each("SELECT V.T, V.K FROM REPL_VERSION V WHERE V.SEAL > ? AND V.SEAL <= ? AND V.NODE = ?",
                      {local_edits_seen_, own.seal, own.node}, [&](Row& r) {
            const auto t = plan_.by_target.find(static_cast<int>(r[0].int_val));
            if (t == plan_.by_target.end() || plan_.tables[t->second].policy != ConflictPolicy::OneWay) return true;
            Item i;
            i.table = t->second;
            i.key = std::move(r[1].str_val);
            found.push_back(std::move(i));
            return true;
        });
    }
    dst_.commit();
    std::erase_if(found, [&](Item& i) {
        const TablePlan& t = plan_.tables[i.table];
        try {
            i.key = source_key(t, i.key);
            return false;
        } catch (const FbError& ex) {
            if (ex.is_network_error()) throw;
            Logger::instance().warn("Link", link_.id + ": " + t.target + " (" + t.target_key.describe(i.key) +
                ") was edited in the target, and its key cannot exist in the source; it stays as it is: " + ex.what());
            return true;
        }
    });
    lookup(found);
    std::set<std::pair<size_t, std::string>> have;
    for (const auto& i : items) have.insert({i.table, i.key});
    for (auto& i : found) {
        if (have.insert({i.table, i.key}).second) items.push_back(std::move(i));
    }
    return own.seal;
}

CycleResult LinkCycle::apply(std::vector<Item>& items, Cursor cursor, bool advance, bool caught_up) {
    Pass p;
    p.caught_up = caught_up;
    int busy = 0;
    for (int n = 0; n < kMaxPasses; ++n) {
        CycleResult res;
        try {
            if (pass(items, p, cursor, advance, res)) return res;
            dst_.rollback();
        } catch (const FbError& ex) {
            dst_.rollback();
            if (!ex.is_transient_lock_error()) throw;
            std::this_thread::sleep_for(std::chrono::milliseconds(20 * ++busy));
        } catch (...) {
            dst_.rollback();
            throw;
        }
    }
    throw std::runtime_error("El destino esta demasiado ocupado para aplicar el lote; se reintentara");
}

void LinkCycle::read_rows(const TablePlan& t, const std::vector<std::string>& keys, const std::function<void(const std::string&, Row&)>& fn) {
    for (size_t from = 0; from < keys.size(); from += t.rows_per_read) {
        Params params;
        for (size_t j = 0; j < t.rows_per_read; ++j) { // the statement always takes the same number of keys
            for (auto& part : RowKey::split(keys[std::min(from + j, keys.size() - 1)])) params.emplace_back(std::move(part));
        }
        src_.for_each(t.rows_sql, params, [&](Row& r) {
            const std::string key = std::move(r[0].str_val);
            r.erase(r.begin());
            fn(key, r);
            return true;
        });
    }
}

// Returns false when the attempt has to be repeated.
bool LinkCycle::pass(std::vector<Item>& items, Pass& p, const Cursor& cursor, bool advance, CycleResult& res) {
    dst_.begin_write(0); // a row in use is left for a moment later: waiting would add up row by row
    dst_.execute("SELECT RDB$SET_CONTEXT('USER_TRANSACTION', 'PM_APPLY', '1') FROM RDB$DATABASE");
    const size_t known_problems = p.held.size() + p.reinsert.size() + p.keep.size() + items.size();
    auto hold = [&](size_t i, const FbError& error) {
        p.held.insert(i);
        if (error.is_transient_lock_error()) items[i].error.reset(); // somebody is using the row: not a problem
        else items[i].error = error;
    };

    // 1. What arrives, identified as in this node.
    std::vector<Params> same;
    std::vector<size_t> same_items;
    std::map<size_t, std::pair<std::vector<Params>, std::vector<size_t>>> converted;
    for (size_t i = 0; i < items.size(); ++i) {
        const Item& it = items[i];
        if (it.pending || p.held.count(i)) continue;
        const TablePlan& t = plan_.tables[it.table];
        const int forced = t.policy != ConflictPolicy::OneWay ? 0 : it.different ? 2 : 1;
        Params tail{it.version.ver, it.version.node, it.base.ver, it.base.node, forced};
        Params row{static_cast<int64_t>(i)};
        if (t.same_key) {
            row.emplace_back(t.target_number);
            row.emplace_back(it.key);
            row.insert(row.end(), tail.begin(), tail.end());
            same.push_back(std::move(row));
            same_items.push_back(i);
        } else {
            for (auto& part : RowKey::split(it.key)) row.emplace_back(std::move(part));
            row.insert(row.end(), tail.begin(), tail.end());
            converted[it.table].first.push_back(std::move(row));
            converted[it.table].second.push_back(i);
        }
    }
    for (const auto& f : dst_.execute_many("INSERT INTO REPL_IN (N, T, K, OP, VER, NODE, BASE_VER, BASE_NODE, FORCED)"
                                           " VALUES (?, ?, ?, 'U', ?, ?, ?, ?, ?)", same)) hold(same_items[f.index], f.error);
    for (auto& [t, load] : converted) {
        for (const auto& f : dst_.execute_many(plan_.tables[t].load_sql, load.first)) hold(load.second[f.index], f.error);
    }

    // 2. Who wins.
    try {
        dst_.execute(kMergeSql, {source_node_});
    } catch (const FbError& ex) {
        if (!ex.is_pk_or_unique_error()) throw;
        return false; // another link has just brought the same new row: compare again, now with it
    }
    std::set<size_t> later;
    std::vector<std::vector<size_t>> winners(plan_.tables.size());
    std::vector<std::pair<size_t, Version>> conflicts;
    dst_.for_each("SELECT N, K, WIN, LOST_VER, LOST_NODE FROM REPL_IN ORDER BY T, K", {}, [&](Row& r) {
        const size_t i = static_cast<size_t>(r[0].int_val);
        items[i].own_key = std::move(r[1].str_val);
        if (r[2].int_val == 0) ++res.known;
        else if (r[2].int_val == 2) later.insert(i);
        else {
            winners[items[i].table].push_back(i);
            if (!r[3].is_null()) conflicts.push_back({i, {r[3].int_val, r[4].int_val}});
        }
        return true;
    });
    // An edit does not lose against a deletion that is not going to be done.
    std::erase_if(conflicts, [&](const auto& c) { return p.keep.count(c.first) > 0; });
    for (const auto& [i, lost] : conflicts) record_conflict(dst_, link_.id, plan_.tables[items[i].table], plan_.charset, items[i].own_key, items[i].version, lost);
    if (before_write) before_write();

    // 3. Rows, parents before children.
    struct Rejected { size_t item; Row row; FbError error; };
    std::vector<Rejected> orphans;
    std::vector<std::vector<size_t>> deletions(plan_.tables.size());
    const std::string mark = "UPDATE REPL_IN SET OP = ? WHERE T = ? AND K = ?";
    auto delete_rows = [&](const TablePlan& t, const std::vector<size_t>& list, const char* op) {
        std::vector<Params> marks, keys;
        for (size_t i : list) {
            marks.push_back({op, t.target_number, items[i].own_key});
            keys.push_back(as_params(t.target_key.exact_params(items[i].own_key)));
        }
        must(dst_.execute_many(mark, marks));
        return dst_.execute_many(t.delete_sql, keys);
    };
    for (size_t ti = 0; ti < plan_.tables.size(); ++ti) {
        const TablePlan& t = plan_.tables[ti];
        if (winners[ti].empty()) continue;
        std::vector<size_t> first;
        for (size_t i : winners[ti]) if (p.reinsert.count(i)) first.push_back(i);
        for (const auto& f : delete_rows(t, first, "X")) hold(first[f.index], f.error);

        std::vector<size_t> pending_items;
        std::vector<Row> pending_rows;
        size_t bytes = 0;
        auto write = [&] {
            std::vector<const Row*> rows;
            for (const auto& r : pending_rows) rows.push_back(&r);
            for (const auto& f : dst_.write_rows(t.upsert_sql, rows)) {
                const size_t i = pending_items[f.index];
                if (f.error.is_foreign_key_error()) orphans.push_back({i, pending_rows[f.index], f.error});
                else if (f.error.is_pk_or_unique_error() && t.can_reinsert && !p.reinsert.count(i)) p.reinsert.insert(i);
                else hold(i, f.error);
            }
            pending_items.clear();
            pending_rows.clear();
            bytes = 0;
        };
        std::map<std::string, size_t> missing;
        std::vector<std::string> keys;
        for (size_t i : winners[ti]) {
            missing[items[i].key] = i;
            keys.push_back(items[i].key);
        }
        bool readable = true;
        try {
            read_rows(t, keys, [&](const std::string& key, Row& row) {
                const auto it = missing.find(key);
                if (it == missing.end()) return;
                pending_items.push_back(it->second);
                missing.erase(it);
                bytes += weight(row);
                pending_rows.push_back(std::move(row));
                if (pending_rows.size() >= kRowsPerWrite || bytes >= kBytesPerWrite) write();
            });
        } catch (const FbError& ex) {
            if (!ex.is_permission_error()) throw;
            for (size_t i : winners[ti]) hold(i, ex);
            readable = false;
        }
        if (!readable) continue;
        if (!pending_rows.empty()) write();
        for (const auto& [key, i] : missing) deletions[ti].push_back(i); // it is no longer in the source
    }
    // A row may reference another one of its own table, or of a cycle of tables, that was written after it.
    for (bool progress = true; progress && !orphans.empty();) {
        progress = false;
        std::vector<Rejected> still;
        for (auto& o : orphans) {
            const auto failed = dst_.write_rows(plan_.tables[items[o.item].table].upsert_sql, {&o.row});
            if (failed.empty()) { progress = true; continue; }
            o.error = failed[0].error;
            still.push_back(std::move(o));
        }
        orphans = std::move(still);
    }
    if (!orphans.empty()) {
        std::set<std::pair<size_t, std::string>> have;
        for (const auto& i : items) have.insert({i.table, i.key});
        size_t added = 0;
        if (p.depth++ < link_.fk_max_depth) {
            for (const auto& o : orphans) {
                for (auto& parent : parents_of(plan_.tables[items[o.item].table], o.row)) {
                    if (!have.insert({parent.table, parent.key}).second) continue;
                    items.push_back(std::move(parent));
                    ++added;
                }
            }
        }
        if (added == 0) for (const auto& o : orphans) hold(o.item, o.error);
    }

    // 4. Deletions, children before parents.
    std::vector<std::pair<size_t, FbError>> refused;
    for (size_t ti = plan_.tables.size(); ti-- > 0;) {
        std::vector<size_t> list;
        for (size_t i : deletions[ti]) if (!p.keep.count(i)) list.push_back(i);
        if (list.empty()) continue;
        for (const auto& f : delete_rows(plan_.tables[ti], list, "D")) {
            if (f.error.is_foreign_key_error()) refused.push_back({list[f.index], f.error});
            else hold(list[f.index], f.error);
        }
    }
    for (bool progress = true; progress && !refused.empty();) {
        progress = false;
        std::vector<std::pair<size_t, FbError>> still;
        for (const auto& [i, error] : refused) {
            const auto failed = delete_rows(plan_.tables[items[i].table], {i}, "D");
            if (failed.empty()) progress = true;
            else still.push_back({i, failed[0].error});
        }
        refused = std::move(still);
    }
    for (const auto& [i, error] : refused) {
        // The target added children that the source does not know. Once it is clear that they are not on their way out,
        // the target keeps the row and gives it a new version, so that it comes back everywhere.
        const bool may_keep = plan_.tables[items[i].table].policy != ConflictPolicy::OneWay;
        if (may_keep && p.caught_up && items[i].attempts >= kAttemptsBeforeKeepingParent) p.keep.insert(i);
        else hold(i, error);
    }
    for (size_t ti = 0; ti < deletions.size(); ++ti) {
        for (size_t i : deletions[ti]) {
            if (!p.keep.count(i)) continue;
            dst_.execute("UPDATE REPL_VERSION SET VER = CAST(? AS BIGINT) + 1, NODE = (SELECT NODE FROM REPL_NODE WHERE ID = 1),"
                         " BASE_VER = ?, BASE_NODE = ? WHERE T = ? AND K = ?",
                         {items[i].version.ver, items[i].version.ver, items[i].version.node, plan_.tables[ti].target_number, items[i].own_key});
        }
    }

    // 5. Did somebody commit an edit of these rows after they were compared? They are locked now, so the answer is final.
    dst_.for_each("SELECT I.N FROM REPL_IN I WHERE I.WIN = 1 AND EXISTS (SELECT 1 FROM REPL_CAPTURE C"
                  " WHERE C.T = I.T AND C.K = I.K AND C.TX <> CURRENT_TRANSACTION)", {}, [&](Row& r) {
        p.held.insert(static_cast<size_t>(r[0].int_val));
        return true;
    });
    if (p.held.size() + p.reinsert.size() + p.keep.size() + items.size() != known_problems) return false;

    // 6. What is owed and how far this link got, together with the data.
    for (size_t i = 0; i < items.size(); ++i) {
        if (items[i].pending || p.held.count(i)) later.insert(i);
        if (p.keep.count(i)) {
            Logger::instance().warn("Link", link_.id + ": " + plan_.tables[items[i].table].target + " (" +
                plan_.tables[items[i].table].target_key.describe(items[i].own_key) +
                ") was deleted in the source but has new rows that depend on it in the target; it is kept and sent back");
        }
    }
    save_owed(items, later, cursor);
    if (advance) {
        const auto moved = dst_.query("UPDATE REPL_CURSOR SET SEAL = ?, SEEN = ?, STAMP = ?, AT_MS = ? WHERE L = ? AND SYNC_NO = ? RETURNING L",
                                      {cursor.seal, cursor.seen, cursor.stamp, utc_now_ms(), cursor.number, cursor.sync_no});
        if (moved.empty() || moved[0][0].is_null()) throw NodesReconciling();
    } else if (dst_.query("SELECT 1 FROM REPL_CURSOR WHERE L = ? AND SYNC_NO = ? WITH LOCK", {cursor.number, cursor.sync_no}).empty()) {
        throw NodesReconciling();
    }
    dst_.commit();

    for (const auto& list : winners) res.applied += static_cast<int64_t>(list.size());
    for (size_t i : later) {
        (items[i].error ? res.failed : res.deferred) += 1;
        if (items[i].error && items[i].error->is_permission_error()) res.denied = true;
    }
    res.conflicts = static_cast<int64_t>(conflicts.size());
    res.parents = p.depth > 0 ? static_cast<int64_t>(std::count_if(items.begin(), items.end(), [](const Item& i) { return i.attempts < 0; })) : 0;
    return true;
}

std::vector<LinkCycle::Item> LinkCycle::parents_of(const TablePlan& t, const Row& row) {
    std::vector<Item> out;
    for (const auto& p : t.parents) {
        const TablePlan& parent = plan_.tables[p.table];
        Params values;
        std::string where;
        for (size_t i = 0; i < p.columns.size(); ++i) {
            const ColumnValue& v = row[p.columns[i]];
            if (v.is_null()) break;
            values.emplace_back(value_to_pk_string(v));
            where += (i ? " AND T." : "T.") + quote_name(p.parent_columns[i]) + " = ?";
        }
        if (values.size() != p.columns.size()) continue; // no reference
        for (auto& r : src_.query("SELECT " + parent.source_key.sql("T.") + " FROM " + quote_name(parent.source) + " T WHERE " + where, values)) {
            Item i;
            i.table = p.table;
            i.key = std::move(r[0].str_val);
            out.push_back(std::move(i));
        }
    }
    lookup(out);
    for (auto& i : out) i.attempts = -1; // brought on behalf of another row
    return out;
}

// The edit that loses is kept whole, in the node where it was made.
void LinkCycle::record_conflict(DbSession& node, const std::string& link, const TablePlan& t, const std::string& charset,
                                const std::string& own_key, const Version& won, const Version& lost) {
    const auto rows = node.query(t.target_row_sql, as_params(t.target_key.exact_params(own_key)));
    ColumnValue content; // null: what lost was a deletion
    if (!rows.empty()) {
        const std::string json = row_to_json(t.target_columns, rows[0]);
        content.kind = ColumnValue::Kind::Blob;
        content.bytes_val.assign(json.begin(), json.end());
    }
    auto text = [](const std::string& s) { ColumnValue v; v.kind = ColumnValue::Kind::Text; v.str_val = s; return v; };
    auto number = [](int64_t n) { ColumnValue v; v.kind = ColumnValue::Kind::Int64; v.int_val = n; return v; };
    const Row row{text(link), text(t.target), text(own_key), number(won.ver), number(won.node),
                  number(lost.ver), number(lost.node), content, text(charset),
                  text(t.policy == ConflictPolicy::Manual ? "O" : "N"), number(utc_now_ms())};
    const auto failed = node.write_rows(
        "INSERT INTO REPL_CONFLICT (ID, LINK, TABLE_NAME, K, WIN_VER, WIN_NODE, LOST_VER, LOST_NODE, LOST_ROW, LOST_CHARSET, STATUS, AT_MS)"
        " VALUES (NEXT VALUE FOR REPL_CONFLICT_SEQ, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)", {&row});
    if (!failed.empty()) throw failed[0].error;
}

void LinkCycle::save_owed(const std::vector<Item>& items, const std::set<size_t>& later, const Cursor& cursor) {
    std::vector<Params> done, again, fresh;
    const int64_t now = utc_now_ms();
    for (size_t i = 0; i < items.size(); ++i) {
        const Item& it = items[i];
        const TablePlan& t = plan_.tables[it.table];
        if (!later.count(i)) {
            done.push_back({cursor.number, t.source_number, it.key});
            continue;
        }
        const Param code = !it.error ? Param(std::nullopt) : Param(static_cast<int64_t>(it.error->is_permission_error() ? isc_no_priv : it.error->code()));
        const Param message = it.error ? Param(std::string(it.error->what()).substr(0, 1000)) : Param(std::nullopt);
        const int attempts = std::max(it.attempts, 0);
        const int64_t next = now + retry_delay_ms(attempts, it.error.has_value());
        if (it.owed) {
            again.push_back({attempts + 1, next, code, message, cursor.number, t.source_number, it.key});
        } else {
            Param own = it.own_key.empty() ? Param(std::nullopt) : Param(it.own_key);
            if (it.own_key.empty() && t.same_key) {
                own = Param(it.key);
            } else if (it.own_key.empty()) {
                try {
                    own = Param(dst_.query(t.to_target_key_sql, as_params(RowKey::split(it.key))).at(0).at(0).str_val);
                } catch (const FbError& ex) { // a key that cannot exist here: there is no row to protect from the purge
                    if (ex.is_network_error()) throw;
                }
            }
            fresh.push_back({cursor.number, t.source_number, it.key, t.source, t.target_number, own, next, now, code, message});
        }
    }
    if (!done.empty() && !dst_.query("SELECT FIRST 1 1 FROM REPL_OWED WHERE L = ?", {cursor.number}).empty()) {
        must(dst_.execute_many("DELETE FROM REPL_OWED WHERE L = ? AND T = ? AND K = ?", done));
    }
    must(dst_.execute_many("UPDATE REPL_OWED SET ATTEMPTS = ?, NEXT_MS = ?, ERROR_CODE = ?, ERROR_MSG = ? WHERE L = ? AND T = ? AND K = ?", again));
    must(dst_.execute_many("UPDATE OR INSERT INTO REPL_OWED (L, T, K, TABLE_NAME, OWN_T, OWN_K, ATTEMPTS, NEXT_MS, SINCE_MS, ERROR_CODE, ERROR_MSG)"
                           " VALUES (?, ?, ?, ?, ?, ?, 1, ?, ?, ?, ?) MATCHING (L, T, K)", fresh));
}

} // namespace petrelmesh
