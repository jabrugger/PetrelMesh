#pragma once

#include "core/types.hpp"

#include <string>
#include <vector>

namespace petrelmesh {

// What the replication user of a node needs for its links and does not have.
struct PermissionReport {
    std::string user;
    std::string error;               // the check itself failed, for example because that user cannot connect
    std::vector<std::string> tables; // replicated tables that will fail
    std::vector<std::string> grants; // statements for an administrator to run, without the final ';'
    bool ok() const { return error.empty() && tables.empty(); }
};

// Connects to `node` as its replication user and prepares, without running them, the statements that its links need:
// SELECT on what it sends, and SELECT, INSERT, UPDATE and DELETE on what it receives. Firebird checks on that occasion
// the triggers too, also those that would exit at once because of the replication guard. It reports one missing
// permission per statement, so there may be more after granting these. Does not throw.
PermissionReport check_permissions(const AppConfig& cfg, const NodeConfig& node);

} // namespace petrelmesh
