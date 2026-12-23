#pragma once

#include "core/types.hpp"

#include <firebird/Interface.h>
#include <string>
#include <vector>

namespace petrelmesh {

// Read a single field at index `idx` from a Firebird output message buffer.
// If SQL_BLOB and non-null, reads the full BLOB stream using `att` and `tx`.
ColumnValue read_message_value(
    Firebird::IUtil* util,
    Firebird::ThrowStatusWrapper* status,
    Firebird::IAttachment* att,
    Firebird::ITransaction* tx,
    Firebird::IMessageMetadata* meta,
    const unsigned char* buffer,
    unsigned idx);

// Write a ColumnValue into an input message buffer described by `meta` at `idx`.
// If SQL_BLOB and non-null, creates a BLOB on `att`/`tx` and writes `bytes_val`.
void write_message_value(
    Firebird::IUtil* util,
    Firebird::ThrowStatusWrapper* status,
    Firebird::IAttachment* att,
    Firebird::ITransaction* tx,
    Firebird::IMessageMetadata* meta,
    unsigned char* buffer,
    unsigned idx,
    const ColumnValue& val);

// Write a string representation (e.g. parsed from PK_JSON) into an input message slot
// converting to whatever native SQL type `meta` expects at `idx`.
void write_param_from_string(
    Firebird::IUtil* util,
    Firebird::ThrowStatusWrapper* status,
    Firebird::IMessageMetadata* meta,
    unsigned char* buffer,
    unsigned idx,
    const std::string& text,
    bool is_null = false);

// Parse PK_JSON string into ordered key->string pairs for given PK column names.
std::vector<std::pair<std::string, std::string>> parse_pk_json(
    const std::string& pk_json,
    const std::vector<std::string>& pk_columns);

// Fit text into a CHAR/VARCHAR slot of max_len bytes: only trailing blanks may be dropped, otherwise throws.
std::string fit_text_or_throw(const std::string& s, unsigned max_len, const char* what);

// Convert a ColumnValue into a compact printable/JSON-PK string representation.
std::string value_to_pk_string(const ColumnValue& val);

} // namespace petrelmesh
