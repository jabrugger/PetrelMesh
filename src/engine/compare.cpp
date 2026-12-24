#include "engine/compare.hpp"
#include "core/logger.hpp"
#include "engine/schema_mapping.hpp"
#include "fb/fb_values.hpp"
#include "schema/row_key.hpp"
#include "core/messages.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <functional>
#include <future>
#include <map>
#include <set>
#include <stdexcept>
#include <thread>
#include <unordered_map>

namespace petrelmesh {

namespace {

constexpr int kBuckets = 4096;
constexpr uint64_t kRowsPerPass = 100000; // rows of the source kept in memory at a time
constexpr double kSlowQueryMs = 5;        // a trivial query taking longer means a remote network
constexpr int kOctets = 1;                // RDB$CHARACTER_SET_ID

// RDB$FIELD_TYPE
enum FieldType {
    kSmallint = 7, kInteger = 8, kFloat = 10, kDate = 12, kTime = 13, kChar = 14, kBigint = 16, kBoolean = 23,
    kInt128 = 26, kDouble = 27, kTimeTz = 28, kTimestampTz = 29, kTimestamp = 35, kVarchar = 37, kBlob = 261
};

std::string quote_id(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"') out += '"';
        out += c;
    }
    return out + '"';
}

std::string upper(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

std::string join(const std::vector<std::string>& v, const std::string& sep) {
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) out += (i ? sep : "") + v[i];
    return out;
}

bool is_text(const ColumnMeta& c) { return c.field_type == kChar || c.field_type == kVarchar; }

// FNV-1a with a final mix. Without the mix, sums of digests would cancel out when two rows swap a value.
uint64_t hash64(const std::string& s) {
    uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : s) h = (h ^ c) * 1099511628211ULL;
    h = (h ^ (h >> 30)) * 0xbf58476d1ce4e5b9ULL;
    h = (h ^ (h >> 27)) * 0x94d049bb133111ebULL;
    return h ^ (h >> 31);
}

// ---------------------------------------------------------------------------------------------------------------------
// Values, as compared here
// ---------------------------------------------------------------------------------------------------------------------

struct ColumnRule {
    bool trim = false;     // trailing blanks are padding
    bool as_float = false; // one of the sides only has single precision
};

// Text that is equal exactly when both values hold the same data, even if the column types differ between nodes.
std::string canonical(const ColumnValue& v, const ColumnRule& rule) {
    using Kind = ColumnValue::Kind;
    switch (v.kind) {
        case Kind::Null: return "N";
        case Kind::Boolean: return v.bool_val ? "n1" : "n0";
        case Kind::Text: {
            std::string s = "s" + v.str_val;
            if (rule.trim) {
                while (s.size() > 1 && s.back() == ' ') s.pop_back();
            }
            return s;
        }
        case Kind::Blob: return "s" + std::string(v.bytes_val.begin(), v.bytes_val.end());
        case Kind::Double: {
            char buf[64];
            const double d = v.double_val == 0 ? 0 : v.double_val; // -0 is 0
            const auto r = rule.as_float ? std::to_chars(buf, buf + sizeof(buf), static_cast<float>(d))
                                         : std::to_chars(buf, buf + sizeof(buf), d);
            return "n" + std::string(buf, r.ptr);
        }
        case Kind::Int64:
        case Kind::Int128: {
            std::string s = value_to_pk_string(v);
            if (s.empty()) throw std::runtime_error("cannot convert an INT128 value");
            if (s.find('.') != std::string::npos) { // the scale may differ between nodes
                while (s.back() == '0') s.pop_back();
                if (s.back() == '.') s.pop_back();
            }
            return "n" + s;
        }
        case Kind::Dec16:
        case Kind::Dec34: {
            const std::string s = value_to_pk_string(v);
            if (s.empty()) throw std::runtime_error("cannot convert a DECFLOAT value");
            return "n" + s;
        }
        case Kind::Timestamp: {
            std::string s = value_to_pk_string(v);
            const std::string midnight = " 00:00:00.0000";
            if (s.ends_with(midnight)) s.resize(s.size() - midnight.size()); // what a DATE becomes
            return "d" + s;
        }
        case Kind::Date:
        case Kind::Time: return "d" + value_to_pk_string(v);
        case Kind::TimeTz:
        case Kind::TimestampTz: return "z" + value_to_pk_string(v) + "@" + std::to_string(v.tz_id);
    }
    return "?";
}

std::string printable(const ColumnValue& v, bool octets) {
    if (v.is_null()) return "NULL";
    if (!octets) return value_to_pk_string(v);
    static const char* hex = "0123456789ABCDEF";
    std::string out = "x'";
    for (unsigned char c : v.str_val) {
        out += hex[c >> 4];
        out += hex[c & 15];
    }
    return out + "'";
}

// ---------------------------------------------------------------------------------------------------------------------
// The same digests computed inside Firebird 4+
// ---------------------------------------------------------------------------------------------------------------------

std::string octets(const std::string& expr, int len) {
    return "CAST(" + expr + " AS VARCHAR(" + std::to_string(len) + ") CHARACTER SET OCTETS)";
}

struct SqlPart {
    std::string expr;
    int max_len = 0;
};

// Bytes that identify the value and its end, so that columns can be concatenated.
SqlPart sql_bytes(const ColumnMeta& c, bool is_key) {
    const std::string q = quote_id(c.name);
    const std::string null_mark = ", x'4E')";
    if (is_text(c) || c.field_type == kBlob) {
        const bool trim = is_text(c) && c.charset_id != kOctets && (is_key || c.field_type == kChar);
        const std::string t = trim ? "TRIM(TRAILING FROM " + q + ")" : q;
        if (is_text(c) && c.length <= 1000) {
            return {"COALESCE(" + octets("OCTET_LENGTH(" + t + ")", 11) + " || x'3A' || " +
                        octets(t, std::max(c.length, 1)) + null_mark,
                    c.length + 12};
        }
        return {"COALESCE(x'48' || CRYPT_HASH(" + t + " USING SHA256)" + null_mark, 33};
    }
    if (c.field_type == kFloat || c.field_type == kDouble) {
        // The text of a DOUBLE is rounded, so what it leaves out is added.
        const std::string d = "CAST(" + q + " AS DOUBLE PRECISION)";
        const std::string rest = d + " - CAST(CAST(" + d + " AS VARCHAR(32)) AS DOUBLE PRECISION)";
        return {"COALESCE(" + octets(d, 32) + " || x'7E' || " + octets(rest, 32) + " || x'3B'" + null_mark, 66};
    }
    std::string e = octets(q, 64);
    if (c.field_type == kTimeTz || c.field_type == kTimestampTz) { // the same local time occurs twice a year
        e += " || x'7E' || " + octets("EXTRACT(TIMEZONE_HOUR FROM " + q + ")", 6) + " || x'7E' || " +
             octets("EXTRACT(TIMEZONE_MINUTE FROM " + q + ")", 6);
    }
    return {"COALESCE(" + e + " || x'3B'" + null_mark, 79};
}

// Leading 60 bits of a cryptographic digest over the given columns, or 12 bits to choose one of the kBuckets groups.
// Not MOD() or BIN_AND(): old databases often declare external functions with those names, which replace the built-in ones.
std::string sql_digest(const std::vector<const ColumnMeta*>& cols, bool is_key, bool bucket = false) {
    static_assert(kBuckets == 1 << 12);
    std::vector<std::string> groups(1);
    int len = 0;
    for (const auto* c : cols) {
        const SqlPart p = sql_bytes(*c, is_key);
        if (len + p.max_len > 16000) { // a string cannot exceed 32 KB
            groups.emplace_back();
            len = 0;
        }
        groups.back() += (len ? " || " : "") + p.expr;
        len += p.max_len;
    }
    std::string all = groups[0];
    if (groups.size() > 1) {
        for (auto& g : groups) g = "CRYPT_HASH(" + g + " USING SHA256)";
        all = join(groups, " || ");
    }
    const std::string hex = "HEX_ENCODE(CRYPT_HASH(" + all + " USING SHA1))";
    return bucket ? "CAST('0x00000' || LEFT(" + hex + ", 3) AS INTEGER)" : "CAST('0x0' || LEFT(" + hex + ", 15) AS BIGINT)";
}

// Servers can only compute comparable digests when equal bytes mean equal values on both of them.
bool same_bytes(const ColumnMeta& a, const ColumnMeta& b, bool is_key) {
    const bool text_a = is_text(a) || a.field_type == kBlob, text_b = is_text(b) || b.field_type == kBlob;
    if (text_a != text_b) return false;
    if (text_a) {
        if (a.charset_id != b.charset_id || (a.field_type == kBlob) != (b.field_type == kBlob)) return false;
        if (a.field_type == kBlob) return a.sub_type == b.sub_type;
        return (a.length <= 1000) == (b.length <= 1000) && (is_key || a.field_type == b.field_type); // see sql_bytes
    }
    if (!is_key) return true;
    // A key must also fall in the same group on both sides.
    auto is_int = [](const ColumnMeta& c) {
        return c.field_type == kSmallint || c.field_type == kInteger || c.field_type == kBigint || c.field_type == kInt128;
    };
    if (is_int(a) && is_int(b)) return a.scale == b.scale;
    return a.field_type == b.field_type && (a.field_type == kDate || a.field_type == kTime ||
                                            a.field_type == kTimestamp || a.field_type == kBoolean);
}

// ---------------------------------------------------------------------------------------------------------------------
// One table
// ---------------------------------------------------------------------------------------------------------------------

struct Side {
    FbConnection* conn = nullptr;
    std::string table;
    std::vector<const ColumnMeta*> cols; // key columns first; same order on both sides
    std::string key_sql;                 // read with each differing row, for whoever asked for it
};

struct Bucket {
    uint64_t rows = 0;
    std::string digest;
    bool operator==(const Bucket&) const = default;
};
using Buckets = std::map<int, Bucket>;

struct Row {
    std::vector<ColumnValue> key;
    std::vector<uint64_t> cols; // digest of each column; empty => there is no row
    std::string control;        // result of Side::key_sql
    bool matched = false;
};

using DifferenceSink = std::function<bool(const std::string*, const std::string*)>;

struct Pending {
    RowDiff diff;
    std::vector<ColumnValue> key;
    std::vector<uint64_t> src, dst; // as last seen
};

struct TableJob {
    TableCompareResult res;
    Side src, dst;
    size_t key_count = 0;
    std::vector<ColumnRule> rules;
    std::vector<ColumnRule> key_rules;
    std::vector<Pending> pending;
    bool folds = false; // the key ignores case or accents: rows are matched by Side::key_sql, which does it too

    std::string select(const Side& s, bool with_key = false) const {
        std::vector<std::string> names;
        for (const auto* c : s.cols) names.push_back(quote_id(c->name));
        if (with_key && !s.key_sql.empty()) names.push_back(s.key_sql);
        return "SELECT " + join(names, ", ") + " FROM " + quote_id(s.table);
    }
    std::vector<const ColumnMeta*> keys(const Side& s) const {
        return {s.cols.begin(), s.cols.begin() + static_cast<std::ptrdiff_t>(key_count)};
    }
    std::string bucket_sql(const Side& s) const {
        if (folds) return "CAST('0x00000' || LEFT(HEX_ENCODE(CRYPT_HASH(" + s.key_sql + " USING SHA1)), 3) AS INTEGER)";
        return sql_digest(keys(s), true, true);
    }
    std::string key_of(const std::vector<ColumnValue>& row, const std::string& control) const {
        if (folds) return control;
        std::string k;
        for (size_t i = 0; i < key_count; ++i) {
            const std::string c = canonical(row[i], key_rules[i]);
            k += std::to_string(c.size()) + ":" + c;
        }
        return k;
    }
    std::vector<uint64_t> digests(const std::vector<ColumnValue>& row) const {
        std::vector<uint64_t> out;
        out.reserve(row.size());
        for (size_t i = 0; i < row.size(); ++i) out.push_back(hash64(canonical(row[i], rules[i])));
        return out;
    }
};

// Takes the result of Side::key_sql out of the row.
std::string take_control(const Side& s, std::vector<ColumnValue>& row) {
    if (s.key_sql.empty()) return {};
    std::string control = std::move(row.back().str_val);
    row.pop_back();
    return control;
}

int client_bucket(const std::string& key) { return static_cast<int>(hash64(key) % kBuckets); }

Buckets read_buckets(const TableJob& job, const Side& s, FbTransaction& tx) {
    Buckets out;
    if (job.res.server_side) {
        auto stmt = s.conn->prepare(tx, "SELECT " + job.bucket_sql(s) + ", COUNT(*), CAST(SUM(" +
                                            sql_digest(s.cols, false) + ") AS VARCHAR(60)) FROM " + quote_id(s.table) +
                                            " GROUP BY 1");
        stmt->for_each_row(*s.conn, tx, nullptr, [&](std::vector<ColumnValue>& r) {
            out[static_cast<int>(r[0].int_val)] = {static_cast<uint64_t>(r[1].int_val), r[2].str_val};
        });
        return out;
    }
    std::vector<std::pair<uint64_t, uint64_t>> sums(kBuckets);
    auto stmt = s.conn->prepare(tx, job.select(s, job.folds));
    stmt->for_each_row(*s.conn, tx, nullptr, [&](std::vector<ColumnValue>& r) {
        const std::string control = job.folds ? take_control(s, r) : std::string();
        const auto cols = job.digests(r);
        auto& b = sums[static_cast<size_t>(client_bucket(job.key_of(r, control)))];
        ++b.first;
        b.second += hash64(std::string(reinterpret_cast<const char*>(cols.data()), cols.size() * sizeof(uint64_t)));
    });
    for (int i = 0; i < kBuckets; ++i) {
        const auto& b = sums[static_cast<size_t>(i)];
        if (b.first) out[i] = {b.first, std::to_string(b.second)};
    }
    return out;
}

void read_rows(const TableJob& job, const Side& s, FbTransaction& tx, const std::set<int>& buckets,
               const std::function<void(const std::string&, const std::string&, std::vector<ColumnValue>&)>& fn) {
    std::string sql = job.select(s, true);
    if (job.res.server_side) {
        // Not an IN list: before Firebird 5 the digest would be calculated again for each value of the list.
        std::string wanted(static_cast<size_t>(kBuckets), '0');
        for (int b : buckets) wanted[static_cast<size_t>(b)] = '1';
        sql += " WHERE SUBSTRING('" + wanted + "' FROM 1 + " + job.bucket_sql(s) + " FOR 1) = '1'";
    }
    auto stmt = s.conn->prepare(tx, sql);
    stmt->for_each_row(*s.conn, tx, nullptr, [&](std::vector<ColumnValue>& r) {
        const std::string control = take_control(s, r);
        const std::string key = job.key_of(r, control);
        if (!job.res.server_side && !buckets.count(client_bucket(key))) return;
        fn(key, control, r);
    });
}

// Fills kind and columns from the two rows; false when they are equal.
bool describe(const TableJob& job, Pending& p) {
    p.diff.columns.clear();
    if (p.src == p.dst) return false;
    if (p.src.empty() || p.dst.empty()) {
        p.diff.kind = p.dst.empty() ? DiffKind::OnlySource : DiffKind::OnlyTarget;
        return true;
    }
    p.diff.kind = DiffKind::Different;
    for (size_t i = 0; i < p.src.size(); ++i) {
        if (p.src[i] != p.dst[i]) p.diff.columns.push_back(job.src.cols[i]->name);
    }
    return true;
}

std::string printable_key(const TableJob& job, const std::vector<ColumnValue>& key) {
    std::vector<std::string> parts;
    for (size_t i = 0; i < key.size(); ++i) {
        const auto* c = job.src.cols[i];
        parts.push_back(c->name + "=" + printable(key[i], is_text(*c) && c->charset_id == kOctets));
    }
    return join(parts, ", ");
}

void compare_table(TableJob& job, const CompareOptions& opt, const DifferenceSink& sink = nullptr) {
    // One snapshot per side for both reads, so that rows are the ones the digests were computed from.
    auto stx = job.src.conn->start_snapshot();
    auto dtx = job.dst.conn->start_snapshot();
    auto read_both = [&] {
        auto other = std::async(std::launch::async, [&] { return read_buckets(job, job.dst, *dtx); });
        Buckets s = read_buckets(job, job.src, *stx);
        return std::make_pair(std::move(s), other.get());
    };
    std::pair<Buckets, Buckets> b;
    try {
        b = read_both();
    } catch (const FbError& ex) {
        if (!job.res.server_side || ex.is_network_error()) throw;
        Logger::instance().warn("Compare", job.res.source_table + ": the servers could not compute the digests, reading the rows: " + ex.what());
        job.res.server_side = false;
        b = read_both();
    }

    std::vector<std::pair<int, uint64_t>> differing; // bucket, rows to keep in memory
    for (int i = 0; i < kBuckets; ++i) {
        const auto s = b.first.find(i), d = b.second.find(i);
        const Bucket sb = s == b.first.end() ? Bucket{} : s->second, db = d == b.second.end() ? Bucket{} : d->second;
        job.res.source_rows += sb.rows;
        job.res.target_rows += db.rows;
        if (!(sb == db)) differing.emplace_back(i, sb.rows);
    }

    auto add = [&](std::vector<ColumnValue> key, std::vector<uint64_t> s, std::vector<uint64_t> d,
                   const std::string* source_key, const std::string* target_key) {
        if (sink) {
            if (!job.res.truncated && !sink(source_key, target_key)) job.res.truncated = true;
            return;
        }
        if (job.pending.size() >= opt.max_diffs) {
            job.res.truncated = true;
            return;
        }
        Pending p;
        p.diff.key = printable_key(job, key);
        p.key = std::move(key);
        p.src = std::move(s);
        p.dst = std::move(d);
        if (describe(job, p)) job.pending.push_back(std::move(p));
    };
    auto key_values = [&](std::vector<ColumnValue>& r) {
        return std::vector<ColumnValue>(r.begin(), r.begin() + static_cast<std::ptrdiff_t>(job.key_count));
    };

    for (size_t next = 0; next < differing.size() && !job.res.truncated;) {
        std::set<int> pass;
        for (uint64_t rows = 0; next < differing.size(); ++next) {
            if (!pass.empty() && rows + differing[next].second > kRowsPerPass) break;
            rows += differing[next].second;
            pass.insert(differing[next].first);
        }
        std::unordered_map<std::string, Row> rows;
        read_rows(job, job.src, *stx, pass, [&](const std::string& key, const std::string& control, std::vector<ColumnValue>& r) {
            if (!rows.emplace(key, Row{key_values(r), job.digests(r), control}).second) ++job.res.duplicate_keys;
        });
        std::set<std::string> extra;
        read_rows(job, job.dst, *dtx, pass, [&](const std::string& key, const std::string& control, std::vector<ColumnValue>& r) {
            if (job.res.truncated) return;
            const auto it = rows.find(key);
            if (it == rows.end()) {
                if (extra.insert(key).second) add(key_values(r), {}, job.digests(r), nullptr, &control);
                else ++job.res.duplicate_keys;
                return;
            }
            if (it->second.matched) {
                ++job.res.duplicate_keys;
                return;
            }
            it->second.matched = true;
            auto d = job.digests(r);
            if (d != it->second.cols) add(it->second.key, it->second.cols, std::move(d), &it->second.control, &control);
        });
        for (auto& [key, r] : rows) {
            if (!r.matched) add(std::move(r.key), std::move(r.cols), {}, &r.control, nullptr);
        }
    }
    stx->commit();
    dtx->commit();
}

std::vector<uint64_t> read_one(const TableJob& job, const Side& s, FbTransaction& tx, FbStatement& stmt,
                               const std::vector<ColumnValue>& key, std::string& found_key) {
    auto* util = FbLibrary::instance().util();
    Firebird::ThrowStatusWrapper st(FbLibrary::instance().master()->getStatus());
    std::vector<unsigned char> buf;
    try {
        auto* meta = stmt.input_meta();
        buf.assign(std::max<unsigned>(meta->getMessageLength(&st), 1u), 0);
        for (size_t i = 0; i < key.size(); ++i) {
            write_message_value(util, &st, s.conn->raw(), tx.raw(), meta, buf.data(), static_cast<unsigned>(i), key[i]);
        }
    } catch (const Firebird::FbException& ex) {
        FbError err = FbError::from_fb_exception(ex, "compare");
        st.dispose();
        throw err;
    } catch (...) {
        st.dispose();
        throw;
    }
    st.dispose();
    std::vector<uint64_t> out;
    stmt.for_each_row(*s.conn, tx, buf.data(), [&](std::vector<ColumnValue>& r) {
        const std::string control = take_control(s, r);
        out = job.digests(r);
        found_key = job.key_of(r, control);
    });
    return out;
}

// Looks again at the differing rows. Those that became equal were on their way; those that did not move are confirmed.
void recheck(TableJob& job) {
    auto lookup = [&](const Side& s) {
        std::vector<std::string> cond;
        for (const auto* c : job.keys(s)) cond.push_back(quote_id(c->name) + " = ?");
        return job.select(s, true) + " WHERE " + join(cond, " AND ");
    };
    auto stx = job.src.conn->start_snapshot();
    auto dtx = job.dst.conn->start_snapshot();
    auto sstmt = job.src.conn->prepare(*stx, lookup(job.src));
    auto dstmt = job.dst.conn->prepare(*dtx, lookup(job.dst));
    std::vector<Pending> still;
    std::set<std::string> seen; // two keys that only differ in case may be the same row for the database
    for (auto& p : job.pending) {
        std::string key;
        auto s = read_one(job, job.src, *stx, *sstmt, p.key, key);
        std::string other;
        auto d = read_one(job, job.dst, *dtx, *dstmt, p.key, other);
        if (key.empty()) key = other;
        if (!key.empty() && !seen.insert(key).second) continue;
        const bool settled = s == p.src && d == p.dst;
        p.src = std::move(s);
        p.dst = std::move(d);
        if (!describe(job, p)) {
            ++job.res.in_transit;
        } else if (settled) {
            job.res.diffs.push_back(std::move(p.diff));
        } else {
            still.push_back(std::move(p));
        }
    }
    job.pending = std::move(still);
    stx->commit();
    dtx->commit();
}

// Best of a few tries: about two round trips.
double query_ms(FbConnection& conn) {
    auto tx = conn.start_snapshot();
    auto stmt = conn.prepare(*tx, "SELECT 1 FROM RDB$DATABASE");
    double best = 1e9;
    for (int i = 0; i < 5; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        stmt->fetch_all_raw(conn, *tx);
        best = std::min(best, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    tx->commit();
    return best;
}

bool listed(const std::vector<std::string>& v, const std::string& name) {
    return std::any_of(v.begin(), v.end(), [&](const std::string& x) { return upper(x) == upper(name); });
}

TableJob make_job(FbConnection& src, FbConnection& dst, const SchemaMapping& schema, const std::string& name,
                  DigestPlace digests, bool slow_network) {
    const TableMeta& meta = schema.src_tables.at(name);
    const bool servers_can = src.engine_major() >= 4 && dst.engine_major() >= 4;
    TableJob job;
    job.res.source_table = name;
    job.res.target_table = schema.target_table_for(name);
    const auto target = schema.dst_tables.find(job.res.target_table);
    std::vector<std::string> names = schema.src_pk_cols(name);
    job.key_count = names.size();
    if (names.empty()) {
        job.res.skipped = "it has no primary key";
    } else if (target == schema.dst_tables.end()) {
        job.res.skipped = "it does not exist in the target";
    } else {
        const auto replicated = schema.src_select_cols(name);
        for (const auto& c : replicated) {
            if (!listed(names, c)) names.push_back(c);
        }
        for (const auto& c : meta.columns) {
            if (!c.computed && !listed(names, c.name)) job.res.ignored_columns.push_back(c.name);
        }
        job.src = {&src, name, {}, {}};
        job.dst = {&dst, target->first, {}, {}};
        const bool has_blob = std::any_of(meta.columns.begin(), meta.columns.end(), [&](const ColumnMeta& c) {
            return c.field_type == kBlob && listed(names, c.name);
        });
        job.res.server_side = servers_can && (digests == DigestPlace::Servers ||
                                              (digests == DigestPlace::Auto && (slow_network || has_blob)));
        for (size_t i = 0; i < names.size(); ++i) {
            const ColumnMeta* s = meta.find_column(names[i]);
            const ColumnMeta* d = target->second.find_column(schema.target_col_for(name, names[i]));
            if (!s || !d) {
                job.res.skipped = msg("the key column {} is missing", names[i]);
                break;
            }
            const bool is_key = i < job.key_count;
            const bool raw = s->charset_id == kOctets || d->charset_id == kOctets;
            ColumnRule r;
            r.trim = !raw && (s->field_type == kChar || d->field_type == kChar);
            r.as_float = s->field_type == kFloat || d->field_type == kFloat;
            job.rules.push_back(r);
            r.trim = !raw && is_text(*s); // 'a' and 'a ' are the same key
            if (is_key) job.key_rules.push_back(r);
            job.src.cols.push_back(s);
            job.dst.cols.push_back(d);
            if (!same_bytes(*s, *d, is_key)) job.res.server_side = false;
        }
        constexpr int kIgnoresCase = 2; // RDB$COLLATION_ATTRIBUTES
        const auto src_keys = job.keys(job.src), dst_keys = job.keys(job.dst);
        if (job.res.skipped.empty() && std::any_of(src_keys.begin(), src_keys.end(), [](const ColumnMeta* c) { return is_text(*c) && (c->collation_flags & kIgnoresCase); })) {
            auto key_of = [](const TableMeta& t, const std::vector<const ColumnMeta*>& columns) {
                std::vector<std::string> list;
                for (const auto* c : columns) list.push_back(c->name);
                return RowKey(t, list);
            };
            const RowKey a = key_of(meta, src_keys), b = key_of(target->second, dst_keys);
            if (a.same_format(b)) {
                job.folds = true;
                job.src.key_sql = a.sql("");
                job.dst.key_sql = b.sql("");
            }
        }
    }
    return job;
}

} // namespace

std::vector<TableCompareResult> NodeComparer::run(FbConnection& src, FbConnection& dst, const LinkConfig& link,
                                                  const CompareOptions& opt) {
    SchemaMapping schema;
    schema.load(src, dst, link);

    std::vector<std::string> configured;
    for (const auto& r : link.tables) configured.push_back(r.source_table);

    const bool slow_network = opt.digests == DigestPlace::Auto && std::max(query_ms(src), query_ms(dst)) > kSlowQueryMs;

    std::vector<TableJob> jobs;
    for (const auto& [name, meta] : schema.src_tables) {
        if (!opt.table.empty() && upper(opt.table) != upper(name)) continue;
        if (listed(link.exclude_tables, name) || (!configured.empty() && !listed(configured, name))) continue;

        jobs.push_back(make_job(src, dst, schema, name, opt.digests, slow_network));
    }
    if (!opt.table.empty() && jobs.empty()) {
        throw std::runtime_error(msg("Table '{}' does not exist in the source, or the link does not replicate it", opt.table));
    }

    for (auto& job : jobs) {
        if (job.res.skipped.empty()) compare_table(job, opt);
    }

    for (int round = 0; round < opt.recheck_rounds; ++round) {
        if (std::all_of(jobs.begin(), jobs.end(), [](const TableJob& j) { return j.pending.empty(); })) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(opt.recheck_wait_ms));
        for (auto& job : jobs) {
            if (!job.pending.empty()) recheck(job);
        }
    }

    std::vector<TableCompareResult> out;
    for (auto& job : jobs) {
        for (auto& p : job.pending) {
            p.diff.moving = opt.recheck_rounds > 0;
            job.res.diffs.push_back(std::move(p.diff));
        }
        std::sort(job.res.diffs.begin(), job.res.diffs.end(), [](const RowDiff& a, const RowDiff& b) { return a.key < b.key; });
        out.push_back(std::move(job.res));
    }
    return out;
}

void NodeComparer::differences(FbConnection& src, FbConnection& dst, const SchemaMapping& schema, const std::string& table,
                               const std::string& source_key_sql, const std::string& target_key_sql,
                               const std::function<bool(const std::string*, const std::string*)>& fn) {
    const bool slow_network = std::max(query_ms(src), query_ms(dst)) > kSlowQueryMs;
    TableJob job = make_job(src, dst, schema, table, DigestPlace::Auto, slow_network);
    if (!job.res.skipped.empty()) throw std::runtime_error(msg("Table {} cannot be compared: {}", table, job.res.skipped));
    job.src.key_sql = source_key_sql;
    job.dst.key_sql = target_key_sql;
    compare_table(job, {}, fn);
}

} // namespace petrelmesh
