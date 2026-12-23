#pragma once

#include "core/types.hpp"
#include "engine/db_session.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <string>

namespace petrelmesh {

// Forgets the versions of a node that nobody can need any more. Forgetting too soon would bring deleted rows back, so
// a version goes away only when:
//   - it is older than the retention, which has to be longer than the age of any backup that may be restored;
//   - every target of this node confirmed having applied it, and none of them has it pending;
//   - this node then applied everything that its sources had numbered at that moment, where an older version of the
//     same row could still be on its way.
// The highest version forgotten is kept in REPL_NODE.FLOOR_VER: a new edit always gets a higher one.
//
// A neighbour that has said nothing for `max_offline_days`, or was never there in that time, stops being waited for;
// when it comes back it is reconciled.
class NodePurge {
public:
    struct Result {
        int64_t versions = 0;
        std::string waiting_for; // empty when it ran to the end
    };

    // `connect` opens the database of another node; it may throw.
    using Connect = std::function<void(const NodeConfig&, DbSession&)>;
    NodePurge(const AppConfig& cfg, std::string node, Connect connect);

    // Meant to be called every few minutes: the conditions are normally met on the second call.
    Result run(DbSession& own);

private:
    Result erase(DbSession& own, const std::map<int, std::vector<std::string>>& keep, int64_t now);

    AppConfig cfg_;
    std::string node_;
    Connect connect_;
    int64_t upto_ = 0;                       // last batch that may be forgotten; 0 when no round is under way
    std::map<std::string, int64_t> inbound_; // by link: batch of its source that has to be applied here first
};

} // namespace petrelmesh
