#include "engine/node_state.hpp"
#include "core/logger.hpp"
#include "schema/control_schema.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <random>
#include <stdexcept>
#include <thread>

namespace petrelmesh {

namespace {

// Runs in a snapshot that does not wait. A key that an applier is writing raises an error here and is left for the next
// round; it never makes the application wait.
const char* const kSealSql = R"sql(
EXECUTE BLOCK (OFFS BIGINT = ?, LIM INTEGER = ?, STAMP BIGINT = ?, NOW_MS BIGINT = ?)
RETURNS (KEYS INTEGER, SKIPPED INTEGER, S BIGINT) AS
DECLARE T SMALLINT; DECLARE K TYPE OF COLUMN REPL_VERSION.K; DECLARE TS BIGINT; DECLARE N BIGINT; DECLARE F BIGINT;
DECLARE V BIGINT; DECLARE PV BIGINT; DECLARE PN BIGINT; DECLARE BV BIGINT; DECLARE BN BIGINT; DECLARE RECEIVED INTEGER = 0;
BEGIN
  KEYS = 0; SKIPPED = 0; S = 0;
  IF (NOT EXISTS (SELECT 1 FROM REPL_CAPTURE) AND NOT EXISTS (SELECT 1 FROM REPL_VERSION WHERE SEAL IS NULL)) THEN
  BEGIN
    SUSPEND;
    EXIT;
  END
  UPDATE REPL_NODE SET SEAL = SEAL + 1 WHERE ID = 1 RETURNING SEAL, NODE, FLOOR_VER INTO S, N, F;
  FOR SELECT FIRST (:LIM) C.T, C.K, MAX(C.TS) FROM REPL_CAPTURE C GROUP BY C.T, C.K INTO T, K, TS DO
  BEGIN
    V = (TS + OFFS) * 65536;
    PV = NULL;
    SELECT VER, NODE, BASE_VER, BASE_NODE FROM REPL_VERSION WHERE T = :T AND K = :K INTO PV, PN, BV, BN;
    IF (PV IS NULL) THEN
      INSERT INTO REPL_VERSION (T, K, VER, NODE, SEAL, BASE_VER, BASE_NODE)
        VALUES (:T, :K, MAXVALUE(:V, :F + 1), :N, :S, :F, 0);
    ELSE
    BEGIN
      IF (PN <> N) THEN BEGIN BV = PV; BN = PN; END
      UPDATE REPL_VERSION SET VER = MAXVALUE(:V, :PV + 1), NODE = :N, SEAL = :S, BASE_VER = :BV, BASE_NODE = :BN
        WHERE T = :T AND K = :K;
    END
    DELETE FROM REPL_CAPTURE WHERE T = :T AND K = :K;
    KEYS = KEYS + 1;
    WHEN ANY DO SKIPPED = SKIPPED + 1;
  END
  FOR SELECT FIRST (:LIM) V.T, V.K FROM REPL_VERSION V WHERE V.SEAL IS NULL INTO T, K DO
  BEGIN
    UPDATE REPL_VERSION SET SEAL = :S WHERE T = :T AND K = :K AND SEAL IS NULL;
    RECEIVED = RECEIVED + 1;
    WHEN ANY DO SKIPPED = SKIPPED + 1;
  END
  IF (KEYS = 0 AND RECEIVED = 0) THEN
  BEGIN -- everything was in use: an empty batch would only be work for the links
    UPDATE REPL_NODE SET SEAL = SEAL - 1 WHERE ID = 1;
    S = 0;
    SUSPEND;
    EXIT;
  END
  INSERT INTO REPL_SEAL (SEAL, STAMP, AT_MS) VALUES (:S, :STAMP, :NOW_MS);
  SUSPEND;
END)sql";

int64_t random_stamp() {
    static thread_local std::mt19937_64 rng{std::random_device{}()};
    return static_cast<int64_t>(rng() >> 1);
}

} // namespace

SealResult seal_changes(DbSession& node, int64_t clock_offset_ms, int max_keys) {
    SealResult res;
    node.begin_seal();
    try {
        const auto rows = node.query(kSealSql, {clock_offset_ms, max_keys, random_stamp(), utc_now_ms()});
        node.commit();
        if (!rows.empty()) {
            res.keys = rows[0][0].int_val;
            res.skipped = rows[0][1].int_val;
            res.seal = rows[0][2].int_val;
        }
    } catch (const FbError& ex) {
        node.rollback();
        if (!ex.is_transient_lock_error()) throw;
        res.skipped = 1; // another process is sealing this node
    }
    return res;
}

void seal_everything(DbSession& node, int64_t clock_offset_ms, const std::function<void()>& check_stop) {
    node.begin_read();
    const auto last = node.query("SELECT MAX(ID) FROM REPL_CAPTURE");
    node.commit();
    if (last[0][0].is_null()) return;
    for (int waits = 0;;) {
        check_stop();
        const SealResult r = seal_changes(node, clock_offset_ms);
        node.begin_read();
        const bool done = node.query("SELECT FIRST 1 1 FROM REPL_CAPTURE WHERE ID <= ?", {last[0][0].int_val}).empty();
        node.commit();
        if (done) return;
        if (r.keys > 0) continue;
        if (++waits > 100) throw std::runtime_error("Hay filas en uso que impiden numerar los cambios anteriores a la restauracion; se reintentara");
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

std::string pairs_condition(const std::string& alias, size_t n) {
    std::string out;
    for (size_t i = 0; i < n; ++i) out += std::string(i ? " OR " : "(") + "(" + alias + "T = ? AND " + alias + "K = ?)";
    return out + ")";
}

ClockReading read_clock(DbSession& node) {
    const bool zones = node.conn().engine_major() >= 4;
    const std::string sql = zones
        ? "SELECT CAST(DATEDIFF(MILLISECOND FROM TIMESTAMP '1970-01-01 00:00:00 UTC' TO CURRENT_TIMESTAMP) AS BIGINT) FROM RDB$DATABASE"
        : "SELECT CAST(DATEDIFF(MILLISECOND FROM TIMESTAMP '1970-01-01 00:00:00' TO CURRENT_TIMESTAMP) AS BIGINT) FROM RDB$DATABASE";
    ClockReading best;
    int64_t best_trip = INT64_MAX;
    for (int i = 0; i < 3; ++i) { // the fastest answer is the most accurate
        node.begin_read();
        const int64_t before = utc_now_ms();
        const auto rows = node.query(sql);
        const int64_t after = utc_now_ms();
        node.commit();
        if (after - before >= best_trip) continue;
        best_trip = after - before;
        best.offset_ms = before + best_trip / 2 - rows.at(0).at(0).int_val;
    }
    // Every time zone is a multiple of 15 minutes, so the rest is the error of the clock.
    const int64_t quarter = 15 * 60 * 1000;
    best.error_ms = zones ? best.offset_ms
                          : best.offset_ms - std::llround(static_cast<double>(best.offset_ms) / static_cast<double>(quarter)) * quarter;
    return best;
}

Head read_head(DbSession& node) {
    Head h;
    const auto rows = node.query("SELECT N.NODE, N.SEAL, N.FLOOR_VER, S.STAMP FROM REPL_NODE N LEFT JOIN REPL_SEAL S ON S.SEAL = N.SEAL WHERE N.ID = 1");
    if (rows.empty()) throw std::runtime_error("Falta la fila de REPL_NODE: hay que instalar el esquema de control en el nodo");
    h.node = rows[0][0].int_val;
    h.seal = rows[0][1].int_val;
    h.floor = rows[0][2].int_val;
    h.stamp = rows[0][3].int_val;
    return h;
}

Cursor load_cursor(DbSession& target, const std::string& link) {
    const char* sql = "SELECT L, SEAL, SEEN, STAMP, STATE, NOTE, SYNC_NO FROM REPL_CURSOR WHERE LINK = ?";
    auto rows = target.query(sql, {link});
    if (rows.empty()) {
        // Several links may be new at once: one at a time, or two of them take the same number.
        target.query("SELECT ID FROM REPL_NODE WHERE ID = 1 WITH LOCK");
        target.execute("INSERT INTO REPL_CURSOR (L, LINK, SEAL, SEEN, STAMP, SYNC_NO, STATE, AT_MS) "
                       "SELECT COALESCE(MAX(L), 0) + 1, CAST(? AS VARCHAR(64) CHARACTER SET UTF8), 0, 0, 0, 0, 'N', CAST(? AS BIGINT) FROM REPL_CURSOR",
                       {link, utc_now_ms()});
        rows = target.query(sql, {link});
    }
    Cursor c;
    c.number = static_cast<int>(rows.at(0)[0].int_val);
    c.seal = rows[0][1].int_val;
    c.seen = rows[0][2].int_val;
    c.stamp = rows[0][3].int_val;
    c.state = rows[0][4].str_val.empty() ? static_cast<char>(kNew) : rows[0][4].str_val[0];
    c.note = rows[0][5].str_val;
    c.sync_no = static_cast<int>(rows[0][6].int_val);
    return c;
}

void set_cursor_state(DbSession& target, const std::string& link, char state, const std::string& note) {
    target.execute("UPDATE REPL_CURSOR SET STATE = ?, NOTE = ?, AT_MS = ? WHERE LINK = ?",
                   {std::string(1, state), note.substr(0, 2000), utc_now_ms(), link});
}

Regression find_regression(DbSession& source, DbSession& target, const std::string& link) {
    Regression r;
    target.begin_write(5);
    const Cursor c = load_cursor(target, link);
    target.commit();
    source.begin_read();
    if (c.seen > 0) {
        const auto stamp = source.query("SELECT STAMP FROM REPL_SEAL WHERE SEAL = ?", {c.seen});
        if (!stamp.empty()) r.source = stamp[0][0].int_val != c.stamp;
        else if (read_head(source).seal < c.seen) r.source = true;
        else r.target = true; // the source had it and purged it
    }
    const auto ack = source.query("SELECT SEAL, SYNC_NO FROM REPL_ACK WHERE LINK = ?", {link});
    if (!ack.empty()) {
        const int64_t seal = ack[0][0].int_val, sync_no = ack[0][1].int_val;
        r.source = r.source || sync_no < c.sync_no;
        r.target = r.target || seal < 0 || c.sync_no < sync_no || (c.sync_no == sync_no && c.seal < seal);
    }
    source.commit();
    return r;
}

bool needs_another_look(DbSession& source, const std::string& link) {
    source.begin_read();
    const bool yes = !source.query("SELECT 1 FROM REPL_ACK WHERE LINK = ? AND AGAIN = 1", {link}).empty();
    source.commit();
    return yes;
}

void renew_identity(DbSession& node) {
    node.begin_write(10);
    node.execute("UPDATE REPL_NODE SET NODE = ? WHERE ID = 1", {ControlSchema::new_identity()});
    node.commit();
}

bool claim_node(DbSession& node, const std::string& name) {
    node.begin_write(10);
    const auto rows = node.query("SELECT NAME FROM REPL_NODE WHERE ID = 1");
    const bool mine = !rows.empty() && rows[0][0].str_val == name;
    if (!mine) {
        for (const char* table : {"REPL_CURSOR", "REPL_SCOPE", "REPL_OWED", "REPL_ACK"}) node.execute(std::string("DELETE FROM ") + table);
        node.execute("UPDATE REPL_NODE SET NODE = ?, NAME = ? WHERE ID = 1", {ControlSchema::new_identity(), name});
    }
    node.commit();
    return !mine;
}

} // namespace petrelmesh
