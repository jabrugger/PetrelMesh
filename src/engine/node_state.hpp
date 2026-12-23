#pragma once

#include "engine/db_session.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace petrelmesh {

// Version of a row: 48 bits of UTC milliseconds and 16 of counter, plus the identity of the node that wrote it.
struct Version {
    int64_t ver = 0;
    int64_t node = 0;
    bool operator==(const Version&) const = default;
};
// Total order. On a tie the older identity wins: an edit that a restored backup brought back must not beat a later one
// of the same node that the others already have.
inline bool newer(const Version& a, const Version& b) { return a.ver != b.ver ? a.ver > b.ver : a.node < b.node; }
inline int64_t version_time_ms(int64_t ver) { return ver >> 16; }

struct SealResult {
    int64_t keys = 0;    // local edits that got a version
    int64_t skipped = 0; // keys that somebody else was writing; they stay for the next round
    int64_t seal = 0;    // 0 when there was nothing to number
};

// Gives a version to every row that the application changed, and a number to the batch. Numbers are handed out inside
// the transaction that holds the row of REPL_NODE, so they come out in commit order and without gaps.
// `clock_offset_ms` is what has to be added to the clock of the server to get UTC.
SealResult seal_changes(DbSession& node, int64_t clock_offset_ms, int max_keys = 20000);
// Until every edit that is there now has a version, however many they are. It throws if somebody keeps them in use.
void seal_everything(DbSession& node, int64_t clock_offset_ms, const std::function<void()>& check_stop);

// Difference between UTC and the clock that the capture triggers of this node read.
struct ClockReading {
    int64_t offset_ms = 0; // to be added to the times written by the triggers
    int64_t error_ms = 0;  // how wrong the clock of the server is, without counting its time zone
};
ClockReading read_clock(DbSession& node);

// REPL_CURSOR.STATE. Everything but Active means that both nodes have to be reconciled before the link works.
enum LinkPhase : char {
    kNew = 'N',         // never reconciled; the configuration says what to do with the rows that differ
    kWaiting = 'W',     // the operator has to choose
    kReplica = 'P',     // the operator chose: the target becomes a copy of the source
    kMerge = 'M',       // the operator chose: keep the rows of both
    kSourceRules = 'S', // the target went back in time
    kTargetRules = 'T', // the source went back in time
    kBothBack = 'B',    // both did
    kActive = 'A'
};

struct Cursor {
    int number = 0;      // L in the control tables
    int64_t seal = 0;    // last batch applied
    int64_t seen = 0;    // newest batch that the source had when it was read
    int64_t stamp = 0;   // its random stamp
    int sync_no = 0;     // reconciliations of this link
    char state = kNew;
    std::string note;
};
// Condition for `n` pairs of table and key. Each pair goes whole: with T = ? AND K IN (...) Firebird 3 and 4 read every row
// of the table.
std::string pairs_condition(const std::string& alias, size_t n);

// Cursor of `link` in its target; created on first use.
Cursor load_cursor(DbSession& target, const std::string& link);
void set_cursor_state(DbSession& target, const std::string& link, char state, const std::string& note);

struct Head {
    int64_t node = 0, seal = 0, stamp = 0, floor = 0;
};
// Inside the current transaction.
Head read_head(DbSession& node);

// Whether each side of a link went back in time, that is, whether a backup was restored.
// The source did if it does not have the batch that the target remembers having seen, or remembers fewer
// reconciliations. The target, if its cursor is behind what the source knows it had applied. A target that was away for
// so long that the source stopped waiting for it is treated in the same way.
struct Regression { bool source = false, target = false; };
Regression find_regression(DbSession& source, DbSession& target, const std::string& link);

// Whether rows without a version arrived at the source since it was last reconciled with the target of `link`.
bool needs_another_look(DbSession& source, const std::string& link);

// A node that went back in time will hand out numbers that it had already used. With a new identity its versions cannot
// be mistaken for the ones it gave away before.
void renew_identity(DbSession& node);
// A copy of another node's database still carries its identity and cursors. Returns true if it had to be cleaned.
bool claim_node(DbSession& node, const std::string& name);

} // namespace petrelmesh
