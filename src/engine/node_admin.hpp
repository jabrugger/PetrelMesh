#pragma once

#include "core/types.hpp"
#include "engine/db_session.hpp"
#include "schema/capture.hpp"
#include "schema/permissions.hpp"
#include "schema/schema_audit.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace petrelmesh {

// What the operator can see and do in the databases, from the command line or the panel. It works on the control
// tables, so it does not matter whether the replicator is running, or where.

struct NodeSetup {
    std::string engine;
    int triggers = 0;
    int changed_triggers = 0; // created or altered now
    // Who was connected when the triggers changed. A statement that an application had already prepared does not run a
    // trigger that is newer than it: those changes would be missed until the application connects again.
    std::vector<std::string> open_connections;
    std::vector<CapturedTable> problems; // tables whose changes will not replicate, and why
    PermissionReport permissions;
    std::vector<RowAlteringTrigger> altering_triggers; // of the application, on tables that this node receives
};
// Leaves a node ready: control tables, replication user (if there is an administrator password), capture triggers and
// a check of the permissions. It can be repeated; after changing tables or links it has to be.
NodeSetup prepare_node(const AppConfig& cfg, const NodeConfig& node);

// Asks the link to reconcile its nodes again: `replica` leaves the target as the source, `merge` keeps the rows of
// both, and nothing follows the configuration. Whoever runs the link will do it.
void request_sync(const AppConfig& cfg, const std::string& link_id, std::optional<InitialSync> mode);

// State of a link as the control tables tell it. `target` and `source` are connected.
LinkStatus read_link_status(DbSession& source, DbSession& target, const LinkConfig& link);

std::vector<OwedRow> list_owed(DbSession& target, const std::string& node_id, int limit);
// Makes them due now: all of them, those of one link, or the row with `key_hex` in the table `table_number` of it.
int64_t retry_owed(DbSession& target, const std::string& link_id = "", int table_number = 0, const std::string& key_hex = "");

// `names` turns the identities of the nodes into their ids; see read_identity.
std::vector<ConflictRow> list_conflicts(DbSession& node, const std::string& node_id, bool only_open, int limit,
                                        const std::map<int64_t, std::string>& names);
int64_t read_identity(DbSession& node);
bool resolve_conflict(DbSession& node, int64_t id);
// Writes again the edit that lost, as a new edit of this node that replicates like any other.
void restore_conflict(const AppConfig& cfg, const NodeConfig& node, int64_t id);

} // namespace petrelmesh
