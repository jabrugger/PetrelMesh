#include "engine/pair_sync.hpp"
#include "core/config.hpp"
#include "core/logger.hpp"
#include "engine/compare.hpp"
#include "engine/link_cycle.hpp"
#include "schema/control_schema.hpp"
#include "schema/sql_name.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <map>
#include <stdexcept>
#include <thread>

namespace petrelmesh {

namespace {

constexpr size_t kBatch = 500;

// Never lowers a version: the application may have edited the row meanwhile.
const char* const kStampSql =
    "MERGE INTO REPL_VERSION V USING (SELECT CAST(? AS SMALLINT) T, CAST(? AS TYPE OF COLUMN REPL_VERSION.K) K,"
    " CAST(? AS BIGINT) VER FROM RDB$DATABASE) I ON V.T = I.T AND V.K = I.K"
    " WHEN MATCHED AND V.VER < I.VER THEN UPDATE SET VER = I.VER, NODE = (SELECT NODE FROM REPL_NODE WHERE ID = 1), SEAL = NULL,"
    " BASE_VER = 0, BASE_NODE = 0"
    " WHEN NOT MATCHED THEN INSERT (T, K, VER, NODE, SEAL, BASE_VER, BASE_NODE)"
    " VALUES (I.T, I.K, I.VER, (SELECT NODE FROM REPL_NODE WHERE ID = 1), NULL, 0, 0)";

template <typename F>
void retrying_locks(DbSession& db, F f) {
    for (int attempt = 1;; ++attempt) {
        try {
            f();
            return;
        } catch (const FbError& ex) {
            db.rollback();
            if (!ex.is_transient_lock_error() || attempt == 30) throw;
            std::this_thread::sleep_for(std::chrono::milliseconds(20 * attempt));
        }
    }
}

} // namespace

PairSync::PairSync(const AppConfig& cfg, const LinkConfig& link, DbSession& source, DbSession& target, const std::string& connection_charset)
    : cfg_(cfg), link_(link), src_(source), dst_(target), charset_(connection_charset) {
    if (const LinkConfig* b = find_reverse_link(cfg_, link_)) back_ = *b;
}

void PairSync::check_stop() const {
    if (stop_requested && stop_requested()) throw std::runtime_error("La conciliacion se interrumpio; volvera a empezar");
}

bool PairSync::ensure() {
    auto cursor = [](DbSession& target, const std::string& link) {
        target.begin_write(10);
        const Cursor c = load_cursor(target, link);
        target.commit();
        return c;
    };
    const Regression a = find_regression(src_, dst_, link_.id);
    const Regression b = back_ ? find_regression(dst_, src_, back_->id) : Regression{};
    const char out_state = cursor(dst_, link_.id).state;
    const char back_state = back_ ? cursor(src_, back_->id).state : static_cast<char>(kActive);
    const bool source_back = a.source || b.target, target_back = a.target || b.source;

    bool reference_is_source = true;
    const auto choose_as_new = [&] {
        // If both links have an answer, the first one of the configuration rules, whichever of them gets here first.
        const bool back_is_first = back_ && std::any_of(cfg_.links.begin(), cfg_.links.end(), [&, seen = false](const LinkConfig& l) mutable {
            seen = seen || l.id == link_.id;
            return !seen && l.id == back_->id;
        });
        const bool theirs = back_ && back_->initial_sync != InitialSync::Ask && (link_.initial_sync == InitialSync::Ask || back_is_first);
        const InitialSync choice = theirs ? back_->initial_sync : link_.initial_sync;
        reference_is_source = !theirs;
        mode_ = choice == InitialSync::Replica ? Mode::Replica : choice == InitialSync::Merge ? Mode::Merge : Mode::Ask;
        start(kNew, kNew);
    };
    auto is = [&](char s) { return out_state == s || back_state == s; };
    if (source_back || target_back) {
        if (source_back) renew_identity(src_);
        if (target_back) renew_identity(dst_);
        mode_ = Mode::Restored;
        both_back_ = source_back && target_back;
        reference_is_source = target_back && !source_back;
        Logger::instance().warn("Sync", link_.source + " / " + link_.target + ": " +
            (both_back_ ? "both nodes" : source_back ? link_.source : link_.target) +
            " went back in time (a restored backup, or too long without connection); reconciling");
        start(both_back_ ? kBothBack : reference_is_source ? kSourceRules : kTargetRules,
              both_back_ ? kBothBack : reference_is_source ? kTargetRules : kSourceRules);
    } else if (out_state == kActive && back_state == kActive && !needs_another_look(src_, link_.id) &&
               !(back_ && needs_another_look(dst_, back_->id))) {
        if (!scope_grew()) return true;
        choose_as_new();
        Logger::instance().info("Sync", link_.source + " / " + link_.target + ": there are new tables or columns; reconciling them");
    } else if (is(kSourceRules) || is(kTargetRules) || is(kBothBack)) {
        mode_ = Mode::Restored; // it was interrupted
        both_back_ = is(kBothBack);
        reference_is_source = out_state == kSourceRules || back_state == kTargetRules;
        start(both_back_ ? kBothBack : reference_is_source ? kSourceRules : kTargetRules,
              both_back_ ? kBothBack : reference_is_source ? kTargetRules : kSourceRules);
    } else if (is(kReplica) || is(kMerge)) {
        mode_ = is(kReplica) ? Mode::Replica : Mode::Merge;
        const char chosen = is(kReplica) ? kReplica : kMerge;
        reference_is_source = out_state == chosen;
        start(reference_is_source ? chosen : static_cast<char>(kNew), reference_is_source ? static_cast<char>(kNew) : chosen);
    } else if (is(kWaiting)) {
        return false;
    } else {
        choose_as_new();
    }

    if (mode_ == Mode::Restored) {
        // The edits that the backup brought back without a version get one before comparing. Later they would pass for
        // new ones, however old the backup is.
        for (DbSession* db : {&src_, &dst_}) {
            const ClockReading clock = read_clock(*db);
            if (std::llabs(clock.error_ms) > cfg_.general.clock_max_sec * 1000LL) {
                throw std::runtime_error("El reloj de un servidor difiere " + std::to_string(clock.error_ms / 1000) +
                                         " s del de este equipo: los nodos se conciliaran cuando se corrija");
            }
            seal_everything(*db, clock.offset_ms, [&] { check_stop(); });
        }
    }
    auto head_of = [](DbSession& db) {
        db.begin_read();
        const Head h = read_head(db);
        db.commit();
        return h;
    };
    const Head source_head = head_of(src_), target_head = head_of(dst_);
    source_floor_ = source_head.floor;
    target_floor_ = target_head.floor;
    source_node_ = source_head.node;
    target_node_ = target_head.node;
    if (both_back_) reference_is_source = source_floor_ >= target_floor_;

    build_plans();

    report_ = {};
    answered_ = mode_ != Mode::Ask;
    std::vector<std::pair<const TablePlan*, bool>> copies;
    std::vector<Task> imposed; // one_way tables that differ, until it is known that there is nothing to ask
    for (const Task& t : tasks(reference_is_source)) {
        check_stop();
        if (!grown_.empty() && !(t.out && grown_.count({true, t.source_number})) && !(t.back && grown_.count({false, t.target_number}))) continue;
        const bool no_source = is_blank(src_, t.source, t.source_number), no_target = is_blank(dst_, t.target, t.target_number);
        if (no_source && no_target) continue;
        const bool fill = mode_ == Mode::Ask || mode_ == Mode::Merge; // otherwise it depends on which one is the reference
        if (no_target && t.out && (fill || (mode_ == Mode::Replica && t.reference_is_source))) copies.push_back({t.out, true});
        else if (no_source && t.back && (fill || (mode_ == Mode::Replica && !t.reference_is_source))) copies.push_back({t.back, false});
        else if (compare(t) && t.one_way && mode_ == Mode::Ask) imposed.push_back(t);
    }
    if (report_.undecided > 0) {
        report_.note = std::to_string(report_.undecided) + " filas difieren entre " + link_.source + " y " + link_.target +
                       " y ninguna version dice cual vale. Elija con: petrelmesh sync --link " + link_.id +
                       " --mode replica (en esas filas vale " + link_.source + ") o --mode merge (conserva las filas de ambos)";
        finish(kWaiting, report_.note);
        Logger::instance().warn("Sync", report_.note);
        return false;
    }
    answered_ = true;
    for (const Task& t : imposed) compare(t);
    for (const auto& [plan, to_target] : copies) copy(*plan, to_target);
    finish(kActive, "");
    Logger::instance().info("Sync", link_.source + " / " + link_.target + ": ready (" + std::to_string(report_.copied) + " rows copied, " +
                            std::to_string(report_.decided) + " decided)");
    return true;
}

void PairSync::build_plans() {
    if (planned_) return;
    const std::string sc = node_charset(src_.conn(), *cfg_.find_node(link_.source)), tc = node_charset(dst_.conn(), *cfg_.find_node(link_.target));
    out_plan_ = LinkPlan::build(src_.conn(), dst_.conn(), link_, back_ ? &*back_ : nullptr, sc, tc, charset_);
    if (back_) back_plan_ = LinkPlan::build(dst_.conn(), src_.conn(), *back_, &link_, tc, sc, charset_);
    planned_ = true;
}

// Tables or columns that these links did not carry when they were reconciled. What was edited until now in them went by
// without being applied, or was there before the triggers.
bool PairSync::scope_grew() {
    build_plans();
    auto look = [&](DbSession& target, const std::string& link, const LinkPlan& plan, bool to_target) {
        const auto now = plan.scope();
        std::map<int, int64_t> known;
        target.begin_write(10);
        const int number = load_cursor(target, link).number;
        for (const auto& r : target.query("SELECT T, SCOPE FROM REPL_SCOPE WHERE L = ?", {number})) known[static_cast<int>(r[0].int_val)] = r[1].int_val;
        for (const auto& [t, scope] : known) {
            if (now.count(t)) continue; // it does not travel any more; if it comes back it will be reconciled
            target.execute("DELETE FROM REPL_SCOPE WHERE L = ? AND T = ?", {number, t});
            target.execute("DELETE FROM REPL_OWED WHERE L = ? AND T = ?", {number, t});
        }
        target.commit();
        for (const auto& [t, scope] : now) {
            const auto it = known.find(t);
            if (it == known.end() || it->second != scope) grown_.insert({to_target, t});
        }
    };
    retrying_locks(dst_, [&] { look(dst_, link_.id, out_plan_, true); });
    if (back_) retrying_locks(src_, [&] { look(src_, back_->id, back_plan_, false); });
    return !grown_.empty();
}

// Both links start again from the first batch. What the cursors knew about the past is replaced by the number of the
// reconciliation, so that a node restored right after this is noticed too.
void PairSync::start(char out_state, char back_state) {
    auto restart = [](DbSession& source, DbSession& target, const std::string& link, char state) {
        source.begin_read();
        const Head head = read_head(source);
        const auto ack = source.query("SELECT SYNC_NO FROM REPL_ACK WHERE LINK = ?", {link});
        source.commit();
        int sync_no = ack.empty() ? 0 : static_cast<int>(ack[0][0].int_val);
        retrying_locks(target, [&] {
            target.begin_write(10);
            const Cursor c = load_cursor(target, link);
            sync_no = std::max(sync_no, c.sync_no) + 1;
            target.execute("UPDATE REPL_CURSOR SET SEAL = 0, SEEN = ?, STAMP = ?, SYNC_NO = ?, STATE = ?, NOTE = NULL, AT_MS = ? WHERE LINK = ?",
                           {head.seal, head.stamp, sync_no, std::string(1, state), utc_now_ms(), link});
            target.execute("DELETE FROM REPL_OWED WHERE L = ?", {c.number}); // everything is sent again
            target.commit();
        });
        retrying_locks(source, [&] {
            source.begin_write(10);
            source.execute("UPDATE OR INSERT INTO REPL_ACK (LINK, SEAL, SEEN, SYNC_NO, AGAIN, AT_MS) VALUES (?, 0, ?, ?, 0, ?) MATCHING (LINK)",
                           {link, head.seal, sync_no, utc_now_ms()});
            source.commit();
        });
    };
    restart(src_, dst_, link_.id, out_state);
    if (back_) restart(dst_, src_, back_->id, back_state);
}

void PairSync::finish(char state, const std::string& note) {
    auto set = [&](DbSession& target, const std::string& link, const LinkPlan& plan) {
        retrying_locks(target, [&] {
            target.begin_write(10);
            set_cursor_state(target, link, state, note);
            if (state == kActive) {
                const int number = load_cursor(target, link).number;
                target.execute("DELETE FROM REPL_SCOPE WHERE L = ?", {number});
                for (const auto& [t, scope] : plan.scope()) target.execute("INSERT INTO REPL_SCOPE (L, T, SCOPE) VALUES (?, ?, ?)", {number, t, scope});
            }
            target.commit();
        });
    };
    if (back_) set(src_, back_->id, back_plan_);
    set(dst_, link_.id, out_plan_);
}

std::vector<PairSync::Task> PairSync::tasks(bool reference_is_source) const {
    std::vector<Task> list;
    std::vector<bool> taken(back_plan_.tables.size());
    for (const auto& p : out_plan_.tables) {
        Task t;
        t.out = &p;
        t.source = p.source;
        t.target = p.target;
        t.source_number = p.source_number;
        t.target_number = p.target_number;
        t.source_key = p.source_key;
        t.target_key = p.target_key;
        t.one_way = p.policy == ConflictPolicy::OneWay;
        if (const auto it = back_plan_.by_source.find(p.target_number); it != back_plan_.by_source.end() &&
            back_plan_.tables[it->second].target_number == p.source_number) {
            t.back = &back_plan_.tables[it->second];
            taken[it->second] = true;
        }
        t.reference_is_source = reference_is_source || !t.back; // whoever cannot send cannot decide
        list.push_back(std::move(t));
    }
    for (size_t i = 0; i < taken.size(); ++i) {
        if (taken[i]) continue;
        const TablePlan& p = back_plan_.tables[i];
        Task t;
        t.back = &p;
        t.source = p.target;
        t.target = p.source;
        t.source_number = p.target_number;
        t.target_number = p.source_number;
        t.source_key = p.target_key;
        t.target_key = p.source_key;
        t.one_way = p.policy == ConflictPolicy::OneWay;
        t.reference_is_source = false;
        list.push_back(std::move(t));
    }
    return list;
}

// No rows, and nothing known about rows that were deleted.
bool PairSync::is_blank(DbSession& node, const std::string& table, int number) {
    node.begin_read();
    const bool blank = node.query("SELECT FIRST 1 1 FROM " + quote_name(table)).empty() &&
                       node.query("SELECT FIRST 1 1 FROM REPL_VERSION WHERE T = ?", {number}).empty() &&
                       node.query("SELECT FIRST 1 1 FROM REPL_CAPTURE WHERE T = ?", {number}).empty();
    node.commit();
    return blank;
}

// Returns whether there were differences.
bool PairSync::compare(const Task& t) {
    if (on_progress) on_progress("comparando " + t.source);
    std::vector<Difference> batch;
    bool any = false;
    const auto add = [&](const std::string* a, const std::string* b) {
        Difference d;
        d.in_source = a != nullptr;
        d.in_target = b != nullptr;
        if (a) d.source_key = *a;
        if (b) d.target_key = *b;
        any = true;
        batch.push_back(std::move(d));
        if (batch.size() >= kBatch) {
            check_stop();
            decide(t, batch);
            batch.clear();
        }
        return true;
    };
    // The comparison goes in the direction in which the table travels: that is the mapping of columns there is.
    if (t.out) {
        NodeComparer::differences(src_.conn(), dst_.conn(), out_plan_.schema, t.source, t.source_key.sql(""), t.target_key.sql(""), add);
    } else {
        NodeComparer::differences(dst_.conn(), src_.conn(), back_plan_.schema, t.target, t.target_key.sql(""), t.source_key.sql(""),
                                  [&](const std::string* b, const std::string* a) { return add(a, b); });
    }
    if (!batch.empty()) decide(t, batch);
    return any;
}

std::vector<PairSync::Entry> PairSync::entries(DbSession& node, int table, const std::vector<std::string>& keys) {
    constexpr size_t kKeys = 15;
    const std::string these = pairs_condition("", kKeys);
    std::map<std::string, Entry> found;
    node.begin_read();
    for (size_t from = 0; from < keys.size(); from += kKeys) {
        Params params;
        for (size_t j = 0; j < kKeys; ++j) {
            params.emplace_back(table);
            params.emplace_back(keys[std::min(from + j, keys.size() - 1)]);
        }
        node.for_each("SELECT K, VER, NODE FROM REPL_VERSION WHERE " + these, params, [&](Row& r) {
            found[r[0].str_val].version = Version{r[1].int_val, r[2].int_val};
            return true;
        });
        node.for_each("SELECT K FROM REPL_CAPTURE WHERE " + these, params, [&](Row& r) {
            found[r[0].str_val].pending = true;
            return true;
        });
    }
    node.commit();
    std::vector<Entry> out;
    for (const auto& k : keys) {
        const auto it = found.find(k);
        out.push_back(it == found.end() ? Entry{} : it->second);
    }
    return out;
}

void PairSync::decide(const Task& t, std::vector<Difference>& batch) {
    // Each row with the key that it has, or would have, in each node.
    const bool same = t.source_key.same_format(t.target_key);
    auto convert = [&](DbSession& node, const std::string& expression, const std::string& key) {
        Params parts;
        for (auto& p : RowKey::split(key)) parts.emplace_back(std::move(p));
        node.begin_read();
        try {
            std::string out = node.query(expression, parts).at(0).at(0).str_val;
            node.commit();
            return std::optional<std::string>(std::move(out));
        } catch (const FbError& ex) {
            node.rollback();
            if (ex.is_network_error()) throw;
            Logger::instance().warn("Sync", link_.source + " / " + link_.target + ": " + t.source + ": a key of one node cannot exist in the other: " + ex.what());
            return std::optional<std::string>();
        }
    };
    std::erase_if(batch, [&](Difference& d) {
        if (d.in_source && d.in_target) return false;
        if (same) {
            (d.in_source ? d.target_key : d.source_key) = d.in_source ? d.source_key : d.target_key;
        } else if (d.in_source) {
            const auto key = convert(dst_, t.out ? t.out->to_target_key_sql : t.back->to_source_key_sql, d.source_key);
            if (!key) return true; // the link will bring it and tell why it cannot
            d.target_key = *key;
        } else {
            const auto key = convert(src_, t.out ? t.out->to_source_key_sql : t.back->to_target_key_sql, d.target_key);
            if (!key) return true;
            d.source_key = *key;
        }
        return false;
    });
    if (batch.empty()) return;

    if (t.one_way && answered_) { // whatever the versions say
        std::vector<std::string> keys;
        for (const auto& d : batch) keys.push_back(t.out ? d.source_key : d.target_key);
        bring(t.out != nullptr, t.out ? *t.out : *t.back, keys);
        report_.decided += static_cast<int64_t>(keys.size());
        return;
    }

    std::vector<std::string> source_keys, target_keys;
    for (const auto& d : batch) {
        source_keys.push_back(d.source_key);
        target_keys.push_back(d.target_key);
    }
    const auto in_source = entries(src_, t.source_number, source_keys), in_target = entries(dst_, t.target_number, target_keys);
    if (t.one_way) { // asks only about what was there before the installation: the rest is what one_way is for
        for (size_t i = 0; i < batch.size(); ++i) {
            if (!in_source[i].version && !in_source[i].pending && !in_target[i].version && !in_target[i].pending) ++report_.undecided;
        }
        return;
    }
    std::vector<Stamp> to_source, to_target;
    for (size_t i = 0; i < batch.size(); ++i) {
        const Difference& d = batch[i];
        const Entry &a = in_source[i], &b = in_target[i];
        bool source_wins = t.reference_is_source;
        if (a.pending || b.pending) continue; // it is about to get a version
        if (a.version && b.version && !(*a.version == *b.version)) continue;
        const bool one = a.version.has_value() != b.version.has_value(), source_lacks = !a.version;
        // A version older than what the other node purged may be a row that the other node knew was deleted.
        if (one && (a.version ? *a.version : *b.version).ver > (source_lacks ? source_floor_ : target_floor_)) continue;
        // From here on no version tells: neither has one, or the same one was given twice.
        // If the columns grew, the row may have travelled without the new one: whoever edited it has it complete.
        const bool by_source = !grown_.empty() && a.version && b.version && a.version->node == source_node_;
        const bool by_target = !grown_.empty() && a.version && b.version && a.version->node == target_node_;
        if (by_source || by_target) {
            source_wins = by_source;
        } else if (mode_ == Mode::Ask) {
            ++report_.undecided;
            continue;
        }
        if (one) {
            if (both_back_) source_wins = source_lacks;
            if (source_wins != source_lacks) continue;
        } else if (mode_ == Mode::Merge && !a.version && d.in_source != d.in_target) {
            source_wins = d.in_source;
        }
        if (source_wins ? !t.out : !t.back) continue; // it stays as it is: nothing takes it to the other side
        int64_t top = std::max(source_floor_, target_floor_);
        if (a.version) top = std::max(top, a.version->ver);
        if (b.version) top = std::max(top, b.version->ver);
        // Just above what both know. Not the current time: it would beat a later edit made in a third node.
        if (source_wins) to_source.push_back({d.source_key, d.target_key, top + 1, d.in_target, b.version.value_or(Version{})});
        else to_target.push_back({d.target_key, d.source_key, top + 1, d.in_source, a.version.value_or(Version{})});
        ++report_.decided;
    }
    stamp(t, true, to_source);
    stamp(t, false, to_target);
}

void PairSync::stamp(const Task& t, bool source_wins, const std::vector<Stamp>& items) {
    if (items.empty()) return;
    DbSession &winner = source_wins ? src_ : dst_, &loser = source_wins ? dst_ : src_;
    if (mode_ == Mode::Restored) {
        // Nobody chose this one by one, so the rows that are going to be replaced are kept.
        const TablePlan& plan = source_wins ? *t.out : *t.back;
        winner.begin_read();
        const int64_t node = read_head(winner).node;
        winner.commit();
        retrying_locks(loser, [&] {
            loser.begin_write(5);
            for (const auto& s : items) {
                if (s.loses_row) LinkCycle::record_conflict(loser, source_wins ? link_.id : back_->id, plan, charset_, s.loser_key, {s.ver, node}, s.lost);
            }
            loser.commit();
        });
    }
    std::vector<Params> rows;
    for (const auto& s : items) rows.push_back({source_wins ? t.source_number : t.target_number, s.winner_key, s.ver});
    retrying_locks(winner, [&] {
        winner.begin_write(5);
        const auto failed = winner.execute_many(kStampSql, rows);
        if (!failed.empty()) throw failed[0].error;
        winner.commit();
    });
}

void PairSync::bring(bool to_target, const TablePlan& t, const std::vector<std::string>& source_keys) {
    LinkCycle cycle(to_target ? src_ : dst_, to_target ? dst_ : src_, to_target ? link_ : *back_);
    const LinkPlan& plan = to_target ? out_plan_ : back_plan_;
    const size_t table = static_cast<size_t>(&t - plan.tables.data());
    cycle.set_plan(plan);
    for (size_t from = 0; from < source_keys.size(); from += kBatch) {
        check_stop();
        std::vector<LinkCycle::SourceKey> keys;
        for (size_t i = from; i < std::min(source_keys.size(), from + kBatch); ++i) keys.push_back({table, source_keys[i]});
        cycle.bring(keys);
    }
}

// In one transaction, so that an interruption leaves the table empty and not half full. The rows keep the versions they
// had. The ones being edited right now are left for the link: their version does not exist yet.
void PairSync::copy(const TablePlan& t, bool to_target) {
    DbSession &from = to_target ? src_ : dst_, &to = to_target ? dst_ : src_;
    std::vector<std::string> columns;
    for (const auto& c : t.source_columns) columns.push_back("T." + quote_name(c));
    std::string sql = "SELECT " + t.source_key.sql("T.");
    for (const auto& c : columns) sql += ", " + c;
    sql += " FROM " + quote_name(t.source) + " T";
    const std::string number = std::to_string(t.source_number);

    std::vector<std::string> rejected, orphans, keys;
    std::vector<Row> rows;
    int64_t copied = 0;
    from.begin_read();
    if (!from.query("SELECT FIRST 1 1 FROM REPL_CAPTURE WHERE T = " + number).empty()) {
        sql += " WHERE NOT EXISTS (SELECT 1 FROM REPL_CAPTURE C WHERE C.T = " + number + " AND C.K = " + t.source_key.sql("T.") + ")";
    }
    to.begin_write(10);
    try {
        to.execute("SELECT RDB$SET_CONTEXT('USER_TRANSACTION', 'PM_LOAD', '" + std::to_string(t.target_number) + "') FROM RDB$DATABASE");
        auto write = [&] {
            check_stop();
            std::vector<const Row*> list;
            for (const auto& r : rows) list.push_back(&r);
            const auto failed = to.write_rows(t.insert_sql, list);
            for (const auto& f : failed) {
                (f.error.is_foreign_key_error() ? orphans : rejected).push_back(keys[f.index]);
                if (rejected.size() > max_rejected) {
                    throw std::runtime_error("La tabla " + t.target + " rechaza demasiadas filas: " + f.error.what());
                }
            }
            copied += static_cast<int64_t>(rows.size() - failed.size());
            rows.clear();
            keys.clear();
            if (on_progress) on_progress("copiando " + t.source + ": " + std::to_string(copied) + " filas");
        };
        from.for_each(sql, {}, [&](Row& r) {
            keys.push_back(std::move(r[0].str_val));
            r.erase(r.begin());
            rows.push_back(std::move(r));
            if (rows.size() >= 2 * kBatch) write();
            return true;
        });
        if (!rows.empty()) write();
        // Rows that refer to another one of their own table that came after them. Each round goes the other way, so that
        // a chain is solved in one of them whatever its order. What is left goes together with its parents, below.
        while (!orphans.empty()) {
            std::vector<std::string> list;
            list.swap(orphans);
            std::reverse(list.begin(), list.end());
            for (size_t i = 0; i < list.size(); i += t.rows_per_read) {
                Params params;
                std::map<std::string, Row> read;
                for (size_t j = 0; j < t.rows_per_read; ++j) { // the statement always takes the same number of keys
                    for (auto& part : RowKey::split(list[std::min(i + j, list.size() - 1)])) params.emplace_back(std::move(part));
                }
                from.for_each(t.rows_sql, params, [&](Row& r) {
                    std::string key = std::move(r[0].str_val);
                    r.erase(r.begin());
                    read.insert_or_assign(std::move(key), std::move(r));
                    return true;
                });
                for (size_t j = i; j < std::min(list.size(), i + t.rows_per_read); ++j) {
                    const auto it = read.find(list[j]);
                    if (it == read.end()) continue;
                    keys.push_back(list[j]);
                    rows.push_back(std::move(it->second));
                }
                if (rows.size() >= 2 * kBatch) write();
            }
            if (!rows.empty()) write();
            if (orphans.size() > list.size() - list.size() / 10 || orphans.size() == list.size()) break;
        }
        rejected.insert(rejected.end(), orphans.begin(), orphans.end());
        copy_versions(t, from, to, {rejected.begin(), rejected.end()});
        // Some rows may not have a version, and nothing else would tell the other neighbours of this node about them.
        const std::string own = to_target ? (back_ ? back_->id : "") : link_.id;
        to.execute("UPDATE REPL_ACK SET AGAIN = 1 WHERE LINK <> ?", {own});
        to.commit();
        from.commit();
    } catch (...) {
        to.rollback();
        from.rollback();
        throw;
    }
    report_.copied += copied;
    // For example, rows whose parent was being edited, so that it was left for the link.
    bring(to_target, t, rejected);
    report_.copied += static_cast<int64_t>(rejected.size());
}

void PairSync::copy_versions(const TablePlan& t, DbSession& from, DbSession& to, const std::set<std::string>& except) {
    const std::string tail = ", " + std::to_string(t.target_number) + ", CAST(? AS BIGINT), CAST(? AS BIGINT), NULL, CAST(? AS BIGINT), CAST(? AS BIGINT) FROM RDB$DATABASE";
    std::string key = "SELECT CAST(? AS TYPE OF COLUMN REPL_VERSION.K)";
    if (!t.same_key) key = t.to_target_key_sql.substr(0, t.to_target_key_sql.rfind(" FROM RDB$DATABASE"));
    const std::string insert = "INSERT INTO REPL_VERSION (K, T, VER, NODE, SEAL, BASE_VER, BASE_NODE) " + key + tail;
    std::vector<Params> items;
    auto write = [&] {
        check_stop();
        const auto failed = to.execute_many(insert, items);
        if (!failed.empty()) throw failed[0].error;
        items.clear();
    };
    from.for_each("SELECT V.K, V.VER, V.NODE, V.BASE_VER, V.BASE_NODE FROM REPL_VERSION V WHERE V.T = ?"
                  " AND NOT EXISTS (SELECT 1 FROM REPL_CAPTURE C WHERE C.T = V.T AND C.K = V.K)", {t.source_number}, [&](Row& r) {
        if (except.count(r[0].str_val)) return true;
        Params p;
        if (t.same_key) p.emplace_back(r[0].str_val);
        else for (auto& part : RowKey::split(r[0].str_val)) p.emplace_back(std::move(part));
        for (size_t i = 1; i < 5; ++i) p.emplace_back(r[i].int_val);
        items.push_back(std::move(p));
        if (items.size() >= 2 * kBatch) write();
        return true;
    });
    if (!items.empty()) write();
}

} // namespace petrelmesh
