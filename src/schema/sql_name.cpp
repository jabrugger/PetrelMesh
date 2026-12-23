#include "schema/sql_name.hpp"

#include <cctype>

namespace petrelmesh {

std::string upper_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

std::string quote_name(const std::string& name) {
    std::string out = "\"";
    for (char c : name) {
        if (c == '"') out += '"';
        out += c;
    }
    return out + '"';
}

std::string quote_literal(const std::string& text) {
    std::string out = "'";
    for (char c : text) {
        if (c == '\'') out += '\'';
        out += c;
    }
    return out + "'";
}

namespace {

bool is_reserved_fb_keyword(const std::string& ident) {
    static const char* const kReserved[] = {
        "ADD", "ADMIN", "ALL", "ALTER", "AND", "ANY", "AS", "AT", "AVG",
        "BEGIN", "BETWEEN", "BIGINT", "BIT_LENGTH", "BLOB", "BOOLEAN", "BOTH", "BY",
        "CASE", "CAST", "CHAR", "CHAR_LENGTH", "CHARACTER", "CHARACTER_LENGTH", "CHECK",
        "CLOSE", "COLLATE", "COLUMN", "COMMIT", "CONNECT", "CONSTRAINT", "COUNT",
        "CREATE", "CROSS", "CURRENT", "CURRENT_CONNECTION", "CURRENT_DATE",
        "CURRENT_ROLE", "CURRENT_TIME", "CURRENT_TIMESTAMP", "CURRENT_TRANSACTION",
        "CURRENT_USER", "CURSOR", "DATE", "DAY", "DEC", "DECIMAL", "DECLARE",
        "DEFAULT", "DELETE", "DETERMINISTIC", "DISCONNECT", "DISTINCT", "DOUBLE",
        "DROP", "ELSE", "END", "ESCAPE", "EXECUTE", "EXISTS", "EXTERNAL", "EXTRACT",
        "FALSE", "FETCH", "FILTER", "FLOAT", "FOR", "FOREIGN", "FROM", "FULL",
        "FUNCTION", "GDSCODE", "GLOBAL", "GRANT", "GROUP", "HAVING", "HOUR",
        "IN", "INDEX", "INNER", "INSENSITIVE", "INSERT", "INT", "INTEGER", "INTO",
        "IS", "JOIN", "LEADING", "LEFT", "LIKE", "LONG", "LOWER", "MAX", "MIN",
        "MINUTE", "MONTH", "NATIONAL", "NATURAL", "NCHAR", "NO", "NOT", "NULL",
        "NUMERIC", "OCTET_LENGTH", "OF", "OFFSET", "ON", "ONLY", "OPEN", "OR",
        "ORDER", "OUTER", "OVER", "PARAMETER", "PLAN", "POSITION", "POST_EVENT",
        "PRECISION", "PRIMARY", "PROCEDURE", "RDB$DB_KEY", "REAL", "RECORD_VERSION",
        "RECURSIVE", "REFERENCES", "REGR_AVGX", "RELEASE", "RETURN", "RETURNING_VALUES",
        "RETURNS", "REVOKE", "RIGHT", "ROLLBACK", "ROW", "ROW_COUNT", "ROWS",
        "SAVEPOINT", "SECOND", "SELECT", "SENSITIVE", "SET", "SIMILAR", "SMALLINT",
        "SOME", "SQLCODE", "SQLSTATE", "START", "SUM", "TABLE", "THEN", "TIME",
        "TIMESTAMP", "TO", "TRAILING", "TRIGGER", "TRIM", "TRUE", "UNION", "UNIQUE",
        "UNKNOWN", "UPDATE", "UPPER", "USER", "USING", "VALUE", "VALUES",
        "VARCHAR", "VARIABLE", "VARYING", "VIEW", "WHEN", "WHERE", "WHILE",
        "WITH", "YEAR"
    };
    for (const char* kw : kReserved) {
        if (ident == kw) return true;
    }
    return false;
}

} // namespace

std::string readable_name(const std::string& ident) {
    // Only non-empty uppercase non-reserved SQL identifiers starting with [A-Z] are safe unquoted in Firebird.
    bool simple = !ident.empty() && (ident[0] >= 'A' && ident[0] <= 'Z') && !is_reserved_fb_keyword(ident);
    if (simple) {
        for (unsigned char c : ident) {
            if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '$')) {
                simple = false;
                break;
            }
        }
    }
    if (simple) return ident;
    return quote_name(ident);
}

} // namespace petrelmesh
