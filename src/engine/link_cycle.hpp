#pragma once

#include "core/types.hpp"
#include "engine/db_session.hpp"
#include "engine/link_plan.hpp"
#include "engine/node_state.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace petrelmesh {

struct CycleResult {
    int64_t applied = 0;   // rows written or deleted in the target
    int64_t known = 0;     // versions that the target already had, or newer
    int64_t deferred = 0;  // left for later without an error: somebody was editing the row
    int64_t failed = 0;    // rejected by the target
    int64_t conflicts = 0; // edits of the target that lost against one made without knowing them
    int64_t parents = 0;   // rows fetched because a foreign key needed them
    Cursor cursor;
    Head head;
    bool worked = false;   // there was something to do
    bool denied = false;   // some of the failed ones, for lack of a permission
    bool again = false;    // both nodes have to be reconciled again; see needs_another_look
};

// The other link of the pair started to reconcile the nodes meanwhile: nothing was applied, and it has to be repeated.
struct NodesReconciling : std::runtime_error {
    NodesReconciling() : std::runtime_error("The nodes are being reconciled; the batch will be repeated later") {}
};

// Moves the changes of one link from its source to its target.
class LinkCycle {
public:
    LinkCycle(DbSession& source, DbSession& target, const LinkConfig& link) : src_(source), dst_(target), link_(link) {}

    void set_plan(LinkPlan plan) { plan_ = std::move(plan); }
    const LinkPlan& plan() const noexcept { return plan_; }

    // One batch: the changes after the cursor, and the owed keys whose time has come.
    CycleResult run();
    // The rows owed for lack of a permission are tried at once. For new connections: the ones that were open when the
    // permission was granted do not notice.
    void retry_denied();

    struct SourceKey {
        size_t table;    // position in the plan
        std::string key; // as in the source
    };
    // Brings these rows as they are now in the source, without moving the cursor.
    CycleResult bring(const std::vector<SourceKey>& keys);

    // The key of the source that corresponds to a key of the target.
    std::string source_key(const TablePlan& t, const std::string& target_key);

    // Keeps the row that `node` has as the edit that lost against `won`, in the current transaction.
    static void record_conflict(DbSession& node, const std::string& link, const TablePlan& t, const std::string& charset,
                                const std::string& own_key, const Version& won, const Version& lost);

    // Called once per pass between comparing versions and writing. Only for tests.
    std::function<void()> before_write;

private:
    struct Item {
        size_t table = 0;
        std::string key, own_key;
        Version version, base;
        bool pending = false; // the source has an edit of this row that has no version yet
        bool owed = false;    // it was waiting in REPL_OWED
        bool different = false; // compared: the contents differ, although the versions may not
        int attempts = 0;
        std::optional<FbError> error;
    };
    struct Pass;

    void lookup(std::vector<Item>& items);
    void add_owed(std::vector<Item>& items, const Cursor& cursor);
    int64_t add_local_edits_of_one_way_tables(std::vector<Item>& items);
    void acknowledge(const Cursor& cursor);
    CycleResult apply(std::vector<Item>& items, Cursor cursor, bool advance, bool caught_up);
    bool pass(std::vector<Item>& items, Pass& p, const Cursor& cursor, bool advance, CycleResult& res);
    void read_rows(const TablePlan& t, const std::vector<std::string>& keys, const std::function<void(const std::string&, Row&)>& fn);
    std::vector<Item> parents_of(const TablePlan& t, const Row& row);
    void save_owed(const std::vector<Item>& items, const std::set<size_t>& later, const Cursor& cursor);

    DbSession& src_;
    DbSession& dst_;
    LinkConfig link_;
    LinkPlan plan_;
    int64_t source_node_ = 0;      // identity of the source
    int64_t local_edits_seen_ = 0; // batches of the target already searched for edits of one_way tables
    int64_t acknowledged_ = -1;    // last batch that this process confirmed to the source
    std::chrono::steady_clock::time_point acknowledged_at_{};
};

} // namespace petrelmesh
