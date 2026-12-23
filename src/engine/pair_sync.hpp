#pragma once

#include "core/types.hpp"
#include "engine/db_session.hpp"
#include "engine/link_plan.hpp"
#include "engine/node_state.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace petrelmesh {

// Puts two nodes in order before their links work: when a link is new, when the operator asks for it, and when one of
// them went back in time because a backup was restored.
//
// It copies whole the tables that are empty in one side. In the others it looks for the rows that differ, and only
// gives a version to the ones that no version settles; carrying them is left to the links, which start again from the
// first batch so that both nodes learn every version that the other knows. The applications keep working meanwhile.
class PairSync {
public:
    struct Report {
        int64_t copied = 0;    // rows of tables that were empty
        int64_t decided = 0;   // rows that got a version because nothing else said which one is right
        int64_t undecided = 0; // rows that wait for the operator
        std::string note;
    };

    // `source` and `target` are the nodes of `link`. The link in the opposite direction, if enabled, is included.
    PairSync(const AppConfig& cfg, const LinkConfig& link, DbSession& source, DbSession& target, const std::string& connection_charset);

    // True when the link can work. Returns at once if there is nothing to do.
    bool ensure();
    const Report& report() const noexcept { return report_; }

    static inline size_t max_rejected = 200000; // rows that the other node does not accept before giving up the copy of a table

    std::function<bool()> stop_requested;                    // checked between batches
    std::function<void(const std::string&)> on_progress;

private:
    enum class Mode { Ask, Replica, Merge, Restored };
    struct Task { // one table; seen from the source of the link
        const TablePlan* out = nullptr;  // how it goes to the target; null when it does not
        const TablePlan* back = nullptr; // how it comes back
        std::string source, target;
        int source_number = 0, target_number = 0;
        RowKey source_key, target_key;
        bool one_way = false;
        bool reference_is_source = true;
    };
    struct Difference { std::string source_key, target_key; bool in_source = false, in_target = false; };
    struct Entry { std::optional<Version> version; bool pending = false; };

    void build_plans();
    bool scope_grew();
    void start(char out_state, char back_state);
    void finish(char state, const std::string& note);
    std::vector<Task> tasks(bool reference_is_source) const;
    bool is_blank(DbSession& node, const std::string& table, int number);
    bool compare(const Task& t);
    void decide(const Task& t, std::vector<Difference>& batch);
    std::vector<Entry> entries(DbSession& node, int table, const std::vector<std::string>& keys);
    struct Stamp { std::string winner_key, loser_key; int64_t ver = 0; bool loses_row = false; Version lost; };
    void stamp(const Task& t, bool source_wins, const std::vector<Stamp>& items);
    void copy(const TablePlan& t, bool to_target);
    void copy_versions(const TablePlan& t, DbSession& from, DbSession& to, const std::set<std::string>& except);
    void bring(bool to_target, const TablePlan& t, const std::vector<std::string>& source_keys);
    void check_stop() const;

    AppConfig cfg_;
    LinkConfig link_;
    std::optional<LinkConfig> back_;
    DbSession& src_;
    DbSession& dst_;
    std::string charset_;
    LinkPlan out_plan_, back_plan_;
    Mode mode_ = Mode::Ask;
    bool both_back_ = false;
    bool planned_ = false;
    std::set<std::pair<bool, int>> grown_; // direction (true: to the target) and table; empty: all of them
    int64_t source_node_ = 0, target_node_ = 0;
    bool answered_ = true; // false while it is not known whether the operator has to be asked
    int64_t source_floor_ = 0, target_floor_ = 0;
    Report report_;
};

} // namespace petrelmesh
