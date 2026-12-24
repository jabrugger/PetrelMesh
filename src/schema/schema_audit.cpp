#include "schema/schema_audit.hpp"
#include "core/logger.hpp"
#include "fb/fb_metadata.hpp"
#include "schema/sql_name.hpp"
#include "core/messages.hpp"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <set>
#include <sstream>
#include <stdexcept>

namespace petrelmesh {

namespace {

struct Token {
    std::string text;       // words in upper case; quoted names and texts as they are, without the quotes
    size_t end = 0;         // where it finishes in the source
    char quote = 0;         // ' for a text, " for a quoted name
    bool is(const char* word) const { return !quote && text == word; }
};

// Words, symbols and texts of a PSQL body, without comments.
std::vector<Token> scan(const std::string& s) {
    auto in_word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$' || (c & 0x80); };
    std::vector<Token> out;
    for (size_t i = 0; i < s.size();) {
        const char c = s[i];
        if (std::isspace(static_cast<unsigned char>(c))) { ++i; continue; }
        if (s.compare(i, 2, "--") == 0) { i = std::min(s.find('\n', i), s.size()); continue; }
        if (s.compare(i, 2, "/*") == 0) {
            const size_t end = s.find("*/", i + 2);
            i = end == std::string::npos ? s.size() : end + 2;
            continue;
        }
        if (c == '\'' || c == '"') {
            const size_t end = std::min(s.find(c, i + 1), s.size());
            const size_t next = std::min(end + 1, s.size());
            out.push_back({s.substr(i + 1, end - i - 1), next, c});
            i = next;
            continue;
        }
        size_t end = i + 1;
        if (in_word(c)) while (end < s.size() && in_word(s[end])) ++end;
        out.push_back({upper_ascii(s.substr(i, end - i)), end});
        i = end;
    }
    return out;
}

// The words alone. Texts are left empty, so that their contents are not taken for code.
std::vector<std::string> tokens_of(const std::string& s) {
    std::vector<std::string> out;
    for (auto& t : scan(s)) out.push_back(t.quote == '\'' ? "''" : std::move(t.text));
    out.insert(out.end(), 7, ""); // so that looking ahead is always possible
    return out;
}

// Removes the functions and procedures that a trigger declares for itself: they have their own BEGIN, and what they
// do is not what the trigger does.
std::vector<Token> without_routines(const std::vector<Token>& t) {
    std::vector<Token> out;
    for (size_t i = 0; i < t.size();) {
        if (t[i].is("BEGIN")) { // the body: nothing is declared any more
            out.insert(out.end(), t.begin() + static_cast<std::ptrdiff_t>(i), t.end());
            break;
        }
        if (!t[i].is("DECLARE") || i + 1 >= t.size() || !(t[i + 1].is("FUNCTION") || t[i + 1].is("PROCEDURE"))) {
            out.push_back(t[i++]);
            continue;
        }
        int parentheses = 0, blocks = 0;
        bool has_body = false;
        for (; i < t.size(); ++i) {
            if (t[i].is("(")) ++parentheses;
            else if (t[i].is(")")) --parentheses;
            else if (t[i].is("AS") && parentheses == 0) has_body = true;
            else if (t[i].is(";") && !has_body) { ++i; break; } // only announced; it comes later
            else if (t[i].is("BEGIN") || (t[i].is("CASE") && blocks > 0)) ++blocks;
            else if (t[i].is("END") && blocks > 0 && --blocks == 0) { ++i; break; }
        }
    }
    return out;
}

} // namespace

std::vector<std::string> SchemaAudit::columns_set(const std::string& source) {
    const auto t = tokens_of(source);
    std::set<std::string> set, only_if_null;
    bool into = false; // in the list of variables of SELECT ... INTO, or of RETURNING_VALUES
    for (size_t i = 0; i + 6 < t.size(); ++i) {
        const std::string& before = i > 0 ? t[i - 1] : t.back();
        if (t[i] == "INTO") into = before != "INSERT" && before != "MERGE";
        else if (t[i] == "RETURNING_VALUES") into = true;
        else if (t[i] == ";" || t[i] == "DO") into = false;
        if (t[i] != "NEW" || t[i + 1] != ".") continue;
        const std::string& column = t[i + 2];
        if (t[i + 3] == "IS" && t[i + 4] == "NULL") only_if_null.insert(column);
        const std::string& start = before == ":" && i > 1 ? t[i - 2] : before;
        const bool statement = start == "BEGIN" || start == "THEN" || start == "ELSE" || start == "DO" || start == ";" || start == "END";
        if (into || (statement && t[i + 3] == "=")) {
            if (t[i + 4] == "COALESCE" && t[i + 5] == "(") {
                const size_t arg = t[i + 6] == ":" ? i + 7 : i + 6;
                if (arg + 2 < t.size() && t[arg] == "NEW" && t[arg + 2] == column) continue; // keeps the value it brings
            }
            set.insert(column);
        }
    }
    std::vector<std::string> out;
    std::set_difference(set.begin(), set.end(), only_if_null.begin(), only_if_null.end(), std::back_inserter(out));
    return out;
}

bool SchemaAudit::updates_table(const std::string& source, const std::string& table) {
    const auto t = tokens_of(source);
    for (size_t i = 0; i + 2 < t.size(); ++i) {
        if (t[i] == "UPDATE" && t[i + 1] == table) return true;
        if (t[i] != "INTO" || t[i + 1] != table || i == 0) continue;
        if (i >= 3 && t[i - 1] == "INSERT" && t[i - 2] == "OR" && t[i - 3] == "UPDATE") return true;
        if (t[i - 1] != "MERGE") continue;
        for (size_t j = i; j < t.size() && t[j] != ";"; ++j) if (t[j] == "UPDATE") return true;
    }
    return false;
}

std::vector<RowAlteringTrigger> SchemaAudit::row_altering_triggers(
    FbConnection& conn, const std::string& repl_user, const std::vector<std::string>& tables)
{
    std::vector<RowAlteringTrigger> out;
    for (const auto& t : FbMetadataReader::list_user_triggers(conn)) {
        if (t.inactive || t.table_name.empty() || std::find(tables.begin(), tables.end(), t.table_name) == tables.end()) continue;
        if (trigger_has_guard(t.source, repl_user)) continue;
        const bool before = t.type % 2 == 1;
        RowAlteringTrigger r{t.table_name, t.name, before ? columns_set(t.source) : std::vector<std::string>{}};
        if (!r.columns.empty() || updates_table(t.source, t.table_name)) out.push_back(std::move(r));
    }
    return out;
}

bool SchemaAudit::trigger_has_guard(const std::string& source, const std::string& repl_user) {
    const std::string user = upper_ascii(repl_user);
    bool names_user = false, asks_user = false;
    for (const auto& t : without_routines(scan(source))) {
        const std::string text = t.quote == '\'' ? upper_ascii(t.text) : t.text;
        if (t.quote == '\'' && text == "PETRELMESH_ACTIVE") return true;
        if (t.quote == '\'' && !user.empty() && text == user) names_user = true;
        if (t.quote != '"' && (text == "CURRENT_USER" || text == "USER" || text == "SESSION_USER")) asks_user = true;
    }
    return names_user && asks_user;
}

std::string SchemaAudit::decode_trigger_type(int trigger_type) {
    switch (trigger_type) {
        case 1:   return "BEFORE INSERT";
        case 2:   return "AFTER INSERT";
        case 3:   return "BEFORE UPDATE";
        case 4:   return "AFTER UPDATE";
        case 5:   return "BEFORE DELETE";
        case 6:   return "AFTER DELETE";
        case 17:  return "BEFORE INSERT OR UPDATE";
        case 18:  return "AFTER INSERT OR UPDATE";
        case 25:  return "BEFORE INSERT OR DELETE";
        case 26:  return "AFTER INSERT OR DELETE";
        case 27:  return "BEFORE UPDATE OR DELETE";
        case 28:  return "AFTER UPDATE OR DELETE";
        case 113: return "BEFORE INSERT OR UPDATE OR DELETE";
        case 114: return "AFTER INSERT OR UPDATE OR DELETE";
        default:  return "";
    }
}

std::string SchemaAudit::generate_patched_trigger_ddl(const TriggerInfo& trg) {
    std::string ttype = decode_trigger_type(trg.type);
    if (ttype.empty()) {
        throw std::runtime_error(msg("Unsupported trigger type {} on trigger '{}'", trg.type, trg.name));
    }
    const std::string& src = trg.source;
    const auto tokens = without_routines(scan(src));
    const auto begin = std::find_if(tokens.begin(), tokens.end(), [](const Token& t) { return t.is("BEGIN"); });
    if (begin == tokens.end()) {
        throw std::runtime_error(msg("Cannot find BEGIN keyword in trigger '{}'", trg.name));
    }
    const size_t insert_pos = begin->end;

    std::string patched_body = src.substr(0, insert_pos) +
        "\n  IF (RDB$GET_CONTEXT('USER_SESSION', 'PETRELMESH_ACTIVE') = '1') THEN EXIT;" +
        src.substr(insert_pos);

    std::ostringstream ddl;
    ddl << "CREATE OR ALTER TRIGGER " << readable_name(trg.name)
        << " FOR " << readable_name(trg.table_name) << "\n"
        << (trg.inactive ? "INACTIVE " : "ACTIVE ")
        << ttype
        << " POSITION " << trg.sequence << "\n"
        << patched_body;
    return ddl.str();
}

std::vector<BusinessTriggerAudit> SchemaAudit::audit_business_triggers(
    FbConnection& conn,
    const std::string& repl_user,
    const std::vector<std::string>& tables)
{
    auto triggers = FbMetadataReader::list_user_triggers(conn);
    std::vector<std::string> tables_up;
    tables_up.reserve(tables.size());
    for (const auto& tbl : tables) tables_up.push_back(upper_ascii(tbl));
    std::vector<BusinessTriggerAudit> result;
    for (const auto& t : triggers) {
        if (t.table_name.empty()) {
            continue; // skip database/DDL triggers
        }
        if (!tables_up.empty() && std::find(tables_up.begin(), tables_up.end(), upper_ascii(t.table_name)) == tables_up.end()) {
            continue;
        }
        BusinessTriggerAudit item;
        item.trigger = t;
        item.has_guard = trigger_has_guard(t.source, repl_user);
        if (!item.has_guard) {
            try {
                item.patched_ddl = generate_patched_trigger_ddl(t);
            } catch (...) {
                item.patched_ddl.clear();
            }
        }
        result.push_back(std::move(item));
    }
    return result;
}

std::vector<SequenceAuditItem> SchemaAudit::audit_sequences(FbConnection& conn) {
    std::vector<SequenceAuditItem> items;
    auto tx = conn.start_transaction(true);
    auto stmt = conn.prepare(*tx,
        "SELECT TRIM(RDB$GENERATOR_NAME), COALESCE(RDB$GENERATOR_INCREMENT, 1) "
        "FROM RDB$GENERATORS "
        "WHERE COALESCE(RDB$SYSTEM_FLAG, 0) = 0 "
        "  AND TRIM(RDB$GENERATOR_NAME) NOT STARTING WITH 'REPL_' "
        "ORDER BY 1");
    auto rows = stmt->fetch_all_raw(conn, *tx);
    for (const auto& r : rows) {
        SequenceAuditItem it;
        it.name = r[0].str_val;
        while (!it.name.empty() && it.name.back() == ' ') it.name.pop_back();
        it.increment = r[1].int_val;
        it.collision_risk = (it.increment == 1);
        try {
            auto vstmt = conn.prepare(*tx, "SELECT GEN_ID(" + readable_name(it.name) + ", 0) FROM RDB$DATABASE");
            auto vrows = vstmt->fetch_all_raw(conn, *tx);
            if (!vrows.empty() && !vrows[0].empty()) {
                it.current_value = vrows[0][0].int_val;
            }
        } catch (...) {}
        items.push_back(std::move(it));
    }
    tx->commit();
    return items;
}

} // namespace petrelmesh
