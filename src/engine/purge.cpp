#include "engine/purge.hpp"
#include "core/logger.hpp"
#include "engine/node_state.hpp"
#include "schema/control_schema.hpp"

#include <algorithm>
#include <vector>

namespace petrelmesh {

namespace {

constexpr int64_t kDayMs = 24LL * 3600 * 1000;
constexpr int kPerTransaction = 5000;

// REPL_IN holds the keys that somebody still needs.
const char* const kEraseSql = R"sql(
EXECUTE BLOCK (LIM INTEGER = ?, S1 BIGINT = ?, S2 BIGINT = ?, CUT BIGINT = ?) RETURNS (N INTEGER, LAST_SEAL BIGINT) AS
DECLARE T SMALLINT; DECLARE K TYPE OF COLUMN REPL_VERSION.K; DECLARE V BIGINT; DECLARE S BIGINT; DECLARE TOP BIGINT;
BEGIN
  N = 0; TOP = 0; LAST_SEAL = S1;
  FOR SELECT FIRST (:LIM) V.T, V.K, V.VER, V.SEAL FROM REPL_VERSION V
      WHERE V.SEAL >= :S1 AND V.SEAL <= :S2 AND V.VER < :CUT
        AND NOT EXISTS (SELECT 1 FROM REPL_IN I WHERE I.T = V.T AND I.K = V.K)
        AND NOT EXISTS (SELECT 1 FROM REPL_CAPTURE C WHERE C.T = V.T AND C.K = V.K)
      ORDER BY V.SEAL INTO T, K, V, S DO
  BEGIN
    DELETE FROM REPL_VERSION WHERE T = :T AND K = :K AND VER = :V;
    IF (V > TOP) THEN TOP = V;
    N = N + 1;
    LAST_SEAL = S;
  END
  IF (N > 0) THEN UPDATE REPL_NODE SET FLOOR_VER = MAXVALUE(FLOOR_VER, :TOP) WHERE ID = 1;
  SUSPEND;
END)sql";

} // namespace

NodePurge::NodePurge(const AppConfig& cfg, std::string node, Connect connect)
    : cfg_(cfg), node_(std::move(node)), connect_(std::move(connect)) {}

NodePurge::Result NodePurge::run(DbSession& own) {
    Result res;
    const int64_t now = utc_now_ms(), silent = now - cfg_.general.max_offline_days * kDayMs;
    own.begin_read();
    const Head head = read_head(own);
    struct Ack { int64_t seal, at_ms, sync_no; };
    std::map<std::string, Ack> acks;
    for (const auto& r : own.query("SELECT LINK, SEAL, AT_MS, SYNC_NO FROM REPL_ACK")) acks[r[0].str_val] = {r[1].int_val, r[2].int_val, r[3].int_val};
    struct Inbound { int64_t seal; char state; int64_t at_ms; };
    std::map<std::string, Inbound> cursors;
    for (const auto& r : own.query("SELECT LINK, SEAL, STATE, AT_MS FROM REPL_CURSOR")) {
        cursors[r[0].str_val] = {r[1].int_val, r[2].str_val.empty() ? static_cast<char>(kNew) : r[2].str_val[0], r[3].int_val};
    }
    own.commit();
    // The time without news of a neighbour that was never there counts from now.
    own.begin_write(10);
    for (const auto& l : cfg_.links) {
        if (!l.enabled) continue;
        if (l.source == node_ && !acks.count(l.id)) {
            own.execute("INSERT INTO REPL_ACK (LINK, SEAL, SEEN, SYNC_NO, AGAIN, AT_MS) VALUES (?, 0, 0, 0, 0, ?)", {l.id, now});
            acks[l.id] = {0, now, 0};
        }
        if (l.target == node_ && !cursors.count(l.id)) {
            load_cursor(own, l.id);
            cursors[l.id] = {0, kNew, now};
        }
    }
    own.commit();
    if (upto_ == 0 || upto_ > head.seal) { // the second one, if this node was restored
        upto_ = head.seal;
        inbound_.clear();
    }
    if (upto_ == 0) return res;

    std::map<int, std::vector<std::string>> keep;
    std::vector<std::string> forgotten; // targets that are not waited for
    for (const auto& l : cfg_.links) {
        if (!l.enabled || l.source != node_) continue;
        const Ack& ack = acks.at(l.id);
        if (ack.seal < 0 || ack.at_ms < silent) {
            forgotten.push_back(l.id);
            continue;
        }
        if (ack.seal < upto_) {
            res.waiting_for = l.target;
            return res;
        }
        DbSession other;
        try {
            connect_(*cfg_.find_node(l.target), other);
        } catch (const std::exception&) {
            res.waiting_for = l.target;
            return res;
        }
        // What it confirmed does not count if it was restored since then, or if both are being reconciled.
        const Regression back_in_time = find_regression(own, other, l.id);
        other.begin_write(5);
        const char state = load_cursor(other, l.id).state;
        other.commit();
        if (back_in_time.source || back_in_time.target || state != kActive || needs_another_look(own, l.id)) {
            res.waiting_for = l.target;
            return res;
        }
        other.begin_read();
        other.for_each("SELECT O.T, O.K FROM REPL_OWED O JOIN REPL_CURSOR C ON C.L = O.L WHERE C.LINK = ?", {l.id}, [&](Row& r) {
            keep[static_cast<int>(r[0].int_val)].push_back(std::move(r[1].str_val));
            return true;
        });
        other.commit();
    }
    for (const auto& [link, ack] : acks) {
        const LinkConfig* l = cfg_.find_link(link);
        if (!l || !l->enabled || l->source != node_) forgotten.push_back(link);
    }
    std::vector<std::string> silent_sources; // the same for nodes that only send
    for (const auto& l : cfg_.links) {
        if (!l.enabled || l.target != node_) continue;
        const Inbound& cursor = cursors.at(l.id);
        const auto back = std::find_if(cfg_.links.begin(), cfg_.links.end(), [&](const LinkConfig& x) {
            return x.enabled && x.source == node_ && x.target == l.source;
        });
        if (back != cfg_.links.end() && std::count(forgotten.begin(), forgotten.end(), back->id)) continue;
        const bool may_forget = back == cfg_.links.end() && cursor.at_ms < silent;
        if (cursor.state != kActive && !may_forget) {
            res.waiting_for = l.source;
            return res;
        }
        if (may_forget || !inbound_.count(l.id)) {
            DbSession other;
            try {
                connect_(*cfg_.find_node(l.source), other);
            } catch (const std::exception&) {
                if (may_forget) { // no news, and it does not answer
                    if (cursor.state == kActive) silent_sources.push_back(l.id);
                    continue;
                }
                res.waiting_for = l.source;
                return res;
            }
            const Regression back_in_time = find_regression(other, own, l.id);
            if (cursor.state != kActive || back_in_time.source || back_in_time.target) {
                res.waiting_for = l.source;
                return res;
            }
            other.begin_read();
            const Head theirs = read_head(other);
            // What it applied and has not numbered yet will be in its next batch.
            const bool more = !other.query("SELECT FIRST 1 1 FROM REPL_VERSION WHERE SEAL IS NULL").empty();
            other.commit();
            inbound_.insert({l.id, theirs.seal + (more ? 1 : 0)});
        }
        if (cursor.seal < inbound_[l.id]) {
            res.waiting_for = l.source;
            return res;
        }
    }

    own.begin_write(10);
    for (const auto& id : forgotten) {
        // One that was never reconciled will be anyway, and by what the configuration says: it did not go back in time.
        if (acks.at(id).seal >= 0 && acks.at(id).sync_no > 0) {
            own.execute("UPDATE REPL_ACK SET SEAL = -1 WHERE LINK = ?", {id});
            Logger::instance().warn("Purge", node_ + ": link " + id + " is not waited for any more; it will be reconciled when it works again");
        }
    }
    for (const auto& id : silent_sources) { // AT_MS stays, so that it is not waited for again
        own.execute("UPDATE REPL_CURSOR SET STATE = ? WHERE LINK = ?", {std::string(1, kSourceRules), id});
        Logger::instance().warn("Purge", node_ + ": link " + id + " brings nothing and its source does not answer; it will be reconciled when it does");
    }
    own.commit();
    own.begin_read();
    own.for_each("SELECT OWN_T, OWN_K FROM REPL_OWED WHERE OWN_K IS NOT NULL", {}, [&](Row& r) {
        keep[static_cast<int>(r[0].int_val)].push_back(std::move(r[1].str_val));
        return true;
    });
    own.commit();
    res = erase(own, keep, now);
    upto_ = 0;
    inbound_.clear();
    return res;
}

NodePurge::Result NodePurge::erase(DbSession& own, const std::map<int, std::vector<std::string>>& keep, int64_t now) {
    Result res;
    const int64_t oldest = now - cfg_.general.retention_days * kDayMs;
    own.begin_read();
    // Batches numbered within the retention have nothing to forget.
    const auto last = own.query("SELECT MAX(SEAL) FROM REPL_SEAL WHERE AT_MS < ?", {oldest});
    own.commit();
    const int64_t upto = std::min(upto_, last[0][0].is_null() ? int64_t{0} : last[0][0].int_val);

    std::vector<Params> needed;
    int n = 0;
    for (const auto& [t, keys] : keep) for (const auto& k : keys) needed.push_back({n++, t, k});
    for (int64_t from = 0; upto > 0;) {
        own.begin_write(10);
        for (const auto& f : own.execute_many("INSERT INTO REPL_IN (N, T, K, OP, VER, NODE, BASE_VER, BASE_NODE, FORCED)"
                                              " VALUES (?, ?, ?, 'K', 0, 0, 0, 0, 0)", needed)) {
            if (!f.error.is_pk_or_unique_error()) throw f.error; // the same key may be needed twice; anything else would purge too much
        }
        const auto r = own.query(kEraseSql, {kPerTransaction, from, upto, oldest << 16});
        own.commit();
        res.versions += r[0][0].int_val;
        from = r[0][1].int_val;
        if (r[0][0].int_val < kPerTransaction) break;
    }

    own.begin_write(10);
    // The stamps that some target may still ask for stay.
    own.execute("DELETE FROM REPL_SEAL WHERE SEAL < COALESCE((SELECT MIN(SEEN) FROM REPL_ACK WHERE SEAL >= 0 AND SYNC_NO > 0), 9223372036854775807)"
                " AND SEAL < (SELECT SEAL FROM REPL_NODE WHERE ID = 1) AND AT_MS < ?", {oldest});
    own.execute("DELETE FROM REPL_CONFLICT WHERE STATUS <> 'O' AND AT_MS < ?", {oldest});
    own.commit();
    if (res.versions > 0) Logger::instance().info("Purge", node_ + ": " + std::to_string(res.versions) + " old versions removed");
    return res;
}

} // namespace petrelmesh
