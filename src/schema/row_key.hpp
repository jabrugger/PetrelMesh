#pragma once

#include "core/types.hpp"

#include <string>
#include <utility>
#include <vector>

namespace petrelmesh {

// The key of a row as the control tables store it: the values of its key columns as raw bytes, joined with '|'.
// Inside a value '\' is written "\s" and '|' is written "\p", so two different keys never give the same bytes and the
// values can be taken apart again, which is all that is left of a deleted row.
//
// It is bytes and not text because a column with charset NONE may hold anything, and converting it inside the trigger
// would raise an error in the application. Values that Firebird considers equal give one key: trailing blanks are
// dropped, text is upper-cased when the collation ignores case, and accents are removed when it ignores them.
// That covers letters. Other signs that some collations take for equal, such as "2" and a superscript two, give two keys.
class RowKey {
public:
    RowKey() = default;
    RowKey(const TableMeta& table, const std::vector<std::string>& columns);

    // Why the rows of `table` cannot be identified by `columns`; empty when they can.
    static std::string problem(const TableMeta& table, const std::vector<std::string>& columns, int max_bytes);
    // Longest key that the control tables of a database with this page size can index.
    static int max_bytes_for_page(int page_size);

    // SQL expression that computes the key from a row, for example with prefix "NEW." or "T.".
    std::string sql(const std::string& prefix) const;
    // SQL condition that finds the row. It takes one parameter per part, in order.
    std::string match_sql(const std::string& prefix = "") const;
    // The same, but only if the key of the row is exactly this one: Firebird may take two of them for equal. Before
    // deleting, it matters which of them is there. Its parameters are those of exact_params().
    std::string exact_sql() const;
    std::vector<std::string> exact_params(const std::string& key) const;
    // SQL expression that computes this key from parts read on another node, where the columns are those of `from`.
    // It takes one parameter per part. `*_none` is the charset assumed for text stored with charset NONE on each side.
    std::string convert_sql(const RowKey& from, const std::string& from_none, const std::string& own_none) const;
    // True when a key of one is, byte for byte, a key of the other.
    bool same_format(const RowKey& other) const;
    // True when both take the same texts for equal: neither tells apart capitals or accents that the other does not.
    bool same_equality(const RowKey& other) const;

    size_t size() const noexcept { return parts_.size(); }
    const std::string& column(size_t i) const { return parts_[i].column; }
    int max_length() const;

    static std::vector<std::string> split(const std::string& key);
    // Readable form, for example "ID=5, COD=A".
    std::string describe(const std::string& key) const;

private:
    struct Part {
        std::string column;
        std::string type;    // SQL type, used to convert from another node
        std::string charset; // CHAR and VARCHAR only
        bool text = false;
        bool octets = false;
        bool ignore_case = false;
        std::vector<std::pair<std::string, std::string>> accents; // see ColumnMeta
        int bytes = 0;       // longest value, before escaping
        int chars = 0;       // CHAR and VARCHAR only
    };
    static Part make_part(const ColumnMeta& c);
    static std::string part_sql(const Part& p, const std::string& value);
    bool folds() const;

    std::vector<Part> parts_;
};

} // namespace petrelmesh
