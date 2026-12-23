#pragma once

#include "core/types.hpp"

#include <string>
#include <utility>
#include <vector>

namespace petrelmesh {

// The contents of a row as JSON, to keep the edit that lost a conflict and be able to bring it back.
// Values that are not plain text go in base64: {"base64": "..."}, or {"blob": "..."} for BLOB columns.
std::string row_to_json(const std::vector<std::string>& columns, const std::vector<ColumnValue>& row);
// Column names and values; the values are Null, Text or Blob.
std::vector<std::pair<std::string, ColumnValue>> row_from_json(const std::string& json);

} // namespace petrelmesh
