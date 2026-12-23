#pragma once

#include "core/types.hpp"
#include "fb/fb_connection.hpp"

#include <string>
#include <vector>

namespace petrelmesh {

struct BusinessTriggerAudit {
    TriggerInfo trigger;
    bool has_guard = false;
    std::string patched_ddl;
};

// A trigger that changes the row being written. If it also does so when PetrelMesh writes, the row ends up different
// from the one that arrived, under the same version, and nobody notices.
struct RowAlteringTrigger {
    std::string table;
    std::string name;
    std::vector<std::string> columns; // what it sets; empty if it updates its own table with a statement
};

struct SequenceAuditItem {
    std::string name;
    int64_t current_value = 0;
    int64_t increment = 1;
    bool collision_risk = false; // true when increment == 1 on a multi-master node
};

// Things of the application's own schema that need attention when several nodes write.
class SchemaAudit {
public:
    // Checks if a PSQL trigger body already contains a replication loop/business guard.
    static bool trigger_has_guard(const std::string& source, const std::string& repl_user);

    // Decodes Firebird RDB$TRIGGER_TYPE integer into DDL timing/event clause (e.g. "AFTER INSERT OR UPDATE").
    static std::string decode_trigger_type(int trigger_type);

    // Produces CREATE OR ALTER TRIGGER DDL that exits at once while PetrelMesh applies changes (PETRELMESH_ACTIVE).
    static std::string generate_patched_trigger_ddl(const TriggerInfo& trg);

    // Audits non-system, non-REPL_ triggers on replicated tables.
    static std::vector<BusinessTriggerAudit> audit_business_triggers(
        FbConnection& conn,
        const std::string& repl_user,
        const std::vector<std::string>& tables = {});

    // Columns that a trigger sets in the row it receives. A column that is set only when it is null does not count, as
    // rows that arrive already have it.
    static std::vector<std::string> columns_set(const std::string& source);
    static bool updates_table(const std::string& source, const std::string& table);
    // Active triggers without a guard on `tables` that would alter the rows that arrive.
    static std::vector<RowAlteringTrigger> row_altering_triggers(
        FbConnection& conn, const std::string& repl_user, const std::vector<std::string>& tables);

    // Audits non-system, non-REPL_ sequences/generators for multi-master PK collision risk.
    static std::vector<SequenceAuditItem> audit_sequences(FbConnection& conn);
};

} // namespace petrelmesh
