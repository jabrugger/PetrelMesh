// The replication engine against real Firebird databases. See fb_test_env.hpp for the settings.

#include "core/config.hpp"
#include "core/logger.hpp"
#include "engine/link_cycle.hpp"
#include "engine/link_plan.hpp"
#include "engine/compare.hpp"
#include "engine/coordinator.hpp"
#include "engine/node_admin.hpp"
#include "engine/node_state.hpp"
#include "engine/pair_claim.hpp"
#include "engine/pair_sync.hpp"
#include "engine/purge.hpp"
#include "engine/row_json.hpp"
#include "fb/fb_metadata.hpp"
#include "fb_test_env.hpp"
#include "schema/capture.hpp"
#include "schema/control_schema.hpp"

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <thread>

using namespace petrelmesh;
using namespace petrelmesh::test;

namespace {

// A node with its database, driven step by step instead of by the background workers.
struct Node {
    NodeConfig cfg;
    FbConnection app; // the application
    DbSession own;    // PetrelMesh, to number the changes
    std::string charset;

    Node(const Env& env, const std::string& id, const std::string& db_charset, const std::vector<std::string>& ddl,
         const std::string& conn_charset = "UTF8") : cfg(env.node(id, conn_charset)), charset(db_charset) {
        app.create_database(cfg.database, cfg.user, cfg.password, db_charset);
        app.disconnect();
        app.connect(cfg);
        for (const auto& s : ddl) sql(app, s);
    }
    ~Node() {
        try {
            own.disconnect();
            app.drop_database();
        } catch (const std::exception& ex) {
            std::cerr << "drop " << cfg.id << ": " << ex.what() << "\n";
        }
    }
    void install(const AppConfig& all) {
        ControlSchema::install(app, cfg.id);
        const auto schema = FbMetadataReader::read_all_tables_meta(app);
        const auto res = Capture::install(app, schema, Capture::tables_of(all, cfg.id, schema, ControlSchema::max_key_bytes(app)), true);
        for (const auto& p : res.problems) std::cerr << "  " << cfg.id << "." << p.name << ": " << p.problem << "\n";
        if (!own.conn().is_connected()) own.conn().connect(cfg);
    }
    SealResult seal() { return seal_changes(own, read_clock(own).offset_ms); }
};

struct Link {
    LinkConfig cfg;
    DbSession src, dst;
    LinkCycle cycle;

    Link(const AppConfig& all, const LinkConfig& l, Node& from, Node& to) : cfg(l), cycle(src, dst, l) {
        src.conn().connect(from.cfg);
        dst.conn().connect(to.cfg);
        cycle.set_plan(LinkPlan::build(src.conn(), dst.conn(), l, find_reverse_link(all, l), from.charset, to.charset, from.cfg.charset));
        for (const auto& [table, why] : cycle.plan().problems) std::cerr << "  " << l.id << " " << table << ": " << why << "\n";
    }
};

LinkConfig link(const std::string& from, const std::string& to, ConflictPolicy policy = ConflictPolicy::Newest) {
    LinkConfig l;
    l.id = from + "-" + to;
    l.source = from;
    l.target = to;
    l.conflict = policy;
    return l;
}

struct Net {
    AppConfig cfg;
    std::map<std::string, std::unique_ptr<Node>> nodes;
    std::vector<std::unique_ptr<Link>> links;

    Node& operator[](const std::string& id) { return *nodes.at(id); }
    FbConnection& app(const std::string& id) { return nodes.at(id)->app; }
    void add(const Env& env, const std::string& id, const std::vector<std::string>& ddl, const std::string& charset = "UTF8",
             const std::string& conn_charset = "UTF8") {
        nodes[id] = std::make_unique<Node>(env, id, charset, ddl, conn_charset);
        cfg.nodes.push_back(nodes[id]->cfg);
    }
    void start(const std::vector<LinkConfig>& list) {
        cfg.links = list;
        for (auto& [id, n] : nodes) n->install(cfg);
        for (const auto& l : list) links.push_back(std::make_unique<Link>(cfg, l, (*this)[l.source], (*this)[l.target]));
    }
    Link& operator()(const std::string& id) {
        for (auto& l : links) if (l->cfg.id == id) return *l;
        throw std::runtime_error("no link " + id);
    }
    void seal() { for (auto& [id, n] : nodes) n->seal(); }
    // Rounds until nothing moves.
    void settle(int max_rounds = 60) {
        for (int i = 0; i < max_rounds; ++i) {
            int64_t moved = 0;
            for (auto& [id, n] : nodes) {
                const auto r = n->seal();
                moved += r.keys + r.skipped;
            }
            for (auto& l : links) {
                const auto r = l->cycle.run();
                moved += r.applied + r.deferred;
            }
            if (moved == 0) return;
        }
        std::cerr << "FAILED: the network does not settle\n";
        std::exit(1);
    }
    int64_t owed() {
        int64_t n = 0;
        for (auto& [id, node] : nodes) n += number(node->app, "SELECT COUNT(*) FROM REPL_OWED");
        return n;
    }
    int64_t conflicts(const std::string& id) { return number(app(id), "SELECT COUNT(*) FROM REPL_CONFLICT"); }
    // Every node has the same rows and the same versions.
    void check_equal(const std::vector<std::string>& queries) {
        std::vector<std::string> all = queries;
        all.push_back("SELECT T.NAME, V.K, V.VER, V.NODE FROM REPL_VERSION V JOIN REPL_TABLE T ON T.T = V.T ORDER BY 1, 2");
        const auto& first = *nodes.begin();
        for (const auto& q : all) {
            const std::string expected = table(first.second->app, q);
            for (auto& [id, n] : nodes) {
                const std::string got = table(n->app, q);
                if (got == expected) continue;
                std::cerr << "FAILED: " << first.first << " and " << id << " differ in " << q << "\n--- " << first.first << "\n" << expected
                          << "--- " << id << "\n" << got;
                std::exit(1);
            }
        }
    }
};


const std::vector<std::string> kShop = {
    "CREATE TABLE CUSTOMER (ID INTEGER NOT NULL PRIMARY KEY, NAME VARCHAR(40), CITY VARCHAR(40), NOTES BLOB SUB_TYPE TEXT)",
    "CREATE TABLE INVOICE (ID INTEGER NOT NULL PRIMARY KEY, CUSTOMER_ID INTEGER REFERENCES CUSTOMER (ID), TOTAL NUMERIC(15,2))",
    "CREATE TABLE ITEM (INVOICE_ID INTEGER NOT NULL REFERENCES INVOICE (ID), LINE SMALLINT NOT NULL, CODE VARCHAR(12), QTY NUMERIC(9,3),"
    " PRIMARY KEY (INVOICE_ID, LINE))",
};
const std::vector<std::string> kShopQueries = {"SELECT * FROM CUSTOMER ORDER BY ID", "SELECT * FROM INVOICE ORDER BY ID",
                                               "SELECT * FROM ITEM ORDER BY INVOICE_ID, LINE"};

void test_both_ways(const Env& env) {
    Net net;
    net.add(env, "A", kShop);
    net.add(env, "B", kShop);
    net.start({link("A", "B"), link("B", "A")});

    sql(net.app("A"), "INSERT INTO CUSTOMER VALUES (1, 'Ana', 'Rosario', 'primera')");
    sql(net.app("A"), "INSERT INTO INVOICE VALUES (10, 1, 99.50)");
    sql(net.app("A"), "INSERT INTO ITEM VALUES (10, 1, 'X|1\\', 2.5)");
    sql(net.app("B"), "INSERT INTO CUSTOMER VALUES (2, 'Beto', NULL, NULL)");
    net.settle();
    net.check_equal(kShopQueries);
    REQUIRE_EQ(number(net.app("B"), "SELECT COUNT(*) FROM CUSTOMER"), 2);

    // An edit in each side of different rows, a change of key and a deletion with its children.
    sql(net.app("A"), "UPDATE CUSTOMER SET CITY = 'Santa Fe' WHERE ID = 1");
    sql(net.app("B"), "UPDATE CUSTOMER SET ID = 3 WHERE ID = 2");
    sql(net.app("B"), "DELETE FROM ITEM");
    sql(net.app("B"), "DELETE FROM INVOICE");
    net.settle();
    net.check_equal(kShopQueries);
    REQUIRE_EQ(table(net.app("A"), "SELECT ID, NAME, CITY FROM CUSTOMER ORDER BY ID"), std::string("1|Ana|Santa Fe\n3|Beto|<null>\n"));
    REQUIRE_EQ(number(net.app("A"), "SELECT COUNT(*) FROM INVOICE"), 0);
    REQUIRE_EQ(net.conflicts("A") + net.conflicts("B"), 0);
    REQUIRE_EQ(net.owed(), 0);
    REQUIRE_EQ(number(net.app("A"), "SELECT COUNT(*) FROM REPL_CAPTURE"), 0);

    // A transaction that is undone leaves nothing behind.
    {
        auto tx = net.app("A").start_transaction(false);
        net.app("A").execute_in_tx(*tx, "UPDATE CUSTOMER SET CITY = 'x'");
        tx->rollback();
    }
    REQUIRE_EQ(net["A"].seal().keys, 0);
    std::cout << "[PASS] changes, key changes and deletions travel both ways\n";
}

// Values of every type arrive as they were, one by one and in batches.
void test_every_type(const Env& env) {
    for (bool batches : {true, false}) {
        Net net;
        net.add(env, "A", {});
        net.add(env, "B", {});
        const bool fb4 = net.app("A").engine_major() >= 4;
        std::string ddl = "CREATE TABLE T (ID INTEGER NOT NULL PRIMARY KEY, S SMALLINT, I INTEGER, L BIGINT, N1 NUMERIC(4,1), N2 NUMERIC(9,2),"
                          " N3 NUMERIC(18,4), F FLOAT, D DOUBLE PRECISION, BO BOOLEAN, DT DATE, TM TIME, TS TIMESTAMP, C CHAR(6), V VARCHAR(60),"
                          " O VARCHAR(20) CHARACTER SET OCTETS, X BLOB SUB_TYPE TEXT, Y BLOB SUB_TYPE BINARY";
        if (fb4) ddl += ", I128 INT128, N38 NUMERIC(38,6), D16 DECFLOAT(16), D34 DECFLOAT(34), TMZ TIME WITH TIME ZONE, TSZ TIMESTAMP WITH TIME ZONE";
        for (const char* id : {"A", "B"}) sql(net.app(id), ddl + ")");
        net.start({link("A", "B"), link("B", "A")});
        for (auto& l : net.links) {
            l->src.allow_batches(batches);
            l->dst.allow_batches(batches);
        }

        auto& a = net.app("A");
        sql(a, "INSERT INTO T (ID) VALUES (1)"); // everything null
        sql(a, "INSERT INTO T (ID, S, I, L, N1, N2, N3, F, D, BO, DT, TM, TS, C, V, O, X, Y) VALUES (2, -32768, -2147483648,"
               " -9223372036854775807 - 1, -999.9, -9999999.99, -99999999999999.9999, -3.4e38, 1.25e-290, FALSE,"
               " DATE '0001-01-01', TIME '00:00:00', TIMESTAMP '0001-01-01 00:00:00', '', '', '', '', '')");
        sql(a, "INSERT INTO T (ID, S, I, L, N1, N2, N3, F, D, BO, DT, TM, TS, C, V, O, X, Y) VALUES (3, 32767, 2147483647, 9223372036854775807,"
               " 999.9, 9999999.99, 99999999999999.9999, 1.1754944e-38, 1.7976931348623157e308, TRUE, DATE '9999-12-31', TIME '23:59:59.9999',"
               " TIMESTAMP '9999-12-31 23:59:59.9999', 'ñ', 'Café Ñandú 日本語 😀 ', x'00FF0020', 'línea 1' || ASCII_CHAR(10) || '日本', x'0001FF00')");
        sql(a, "INSERT INTO T (ID, D, F) VALUES (4, 0.1, 0.1)");
        // Contents of several segments.
        sql(a, "EXECUTE BLOCK AS DECLARE X BLOB SUB_TYPE TEXT = ''; DECLARE Y BLOB SUB_TYPE BINARY = ''; DECLARE I INTEGER = 0; BEGIN"
               " WHILE (I < 150) DO BEGIN X = X || RPAD('', 1500, 'añ' || :I); Y = Y || GEN_UUID() || RPAD(GEN_UUID(), 1500, GEN_UUID()); I = I + 1; END"
               " INSERT INTO T (ID, X, Y) VALUES (5, :X, :Y); END");
        if (fb4) {
            sql(a, "UPDATE T SET I128 = CAST('-170141183460469231731687303715884105728' AS INT128), N38 = -12345678901234567890123456789012.654321,"
                   " D16 = CAST('-9.999999999999999E384' AS DECFLOAT(16)), D34 = CAST('1.234567890123456789012345678901234E-6143' AS DECFLOAT(34)),"
                   " TMZ = TIME '10:11:12.1314 -03:00', TSZ = TIMESTAMP '2024-02-29 23:59:59.9999 America/Argentina/Buenos_Aires' WHERE ID = 2");
            sql(a, "UPDATE T SET I128 = CAST('170141183460469231731687303715884105727' AS INT128), N38 = 0.000001, D16 = CAST('Infinity' AS DECFLOAT(16)),"
                   " D34 = 1.50, TMZ = TIME '10:11:12 Europe/Madrid', TSZ = TIMESTAMP '1970-01-01 00:00:00 +14:00' WHERE ID = 3");
        }
        std::string query = "SELECT ID, S, I, L, N1, N2, N3, BO, DT, TM, TS, C || '.', V || '.', CHAR_LENGTH(V), O, X, OCTET_LENGTH(X), HASH(X), OCTET_LENGTH(Y),"
                            " HASH(Y), CAST(F AS VARCHAR(40)), CAST(D AS VARCHAR(40))";
        if (fb4) {
            for (const char* c : {"I128", "N38", "D16", "D34", "TMZ", "TSZ"}) query += std::string(", CAST(") + c + " AS VARCHAR(90))";
        }
        const std::vector<std::string> queries = {query + " FROM T ORDER BY ID"};
        auto check = [&](size_t expected) {
            net.settle();
            REQUIRE_EQ(net.owed(), 0);
            net.check_equal(queries);
            LinkConfig l = link("A", "B"); // and to the last bit, which the text does not show
            CompareOptions opt;
            opt.recheck_rounds = 0;
            opt.digests = DigestPlace::Client;
            const auto r = NodeComparer::run(net.app("A"), net.app("B"), l, opt);
            REQUIRE(r.size() == 1 && r[0].skipped.empty() && r[0].diffs.empty());
            REQUIRE_EQ(r[0].target_rows, expected);
        };
        check(5);
        REQUIRE(number(net.app("B"), "SELECT OCTET_LENGTH(X) FROM T WHERE ID = 5") > 225000);
        REQUIRE(number(net.app("B"), "SELECT OCTET_LENGTH(Y) FROM T WHERE ID = 5") > 220000);
        REQUIRE_EQ(number(net.app("B"), "SELECT COUNT(*) FROM T WHERE ID = 2 AND V = '' AND X IS NOT NULL AND Y IS NOT NULL AND O IS NOT NULL"), 1);

        // From something to nothing and the other way round, starting in the other node.
        sql(net.app("B"), "UPDATE T SET S = NULL, D = NULL, BO = NULL, DT = NULL, V = NULL, O = NULL, X = NULL, Y = NULL WHERE ID IN (3, 5)");
        sql(net.app("B"), "UPDATE T SET S = 1, D = 1e0 / 3e0, BO = TRUE, DT = DATE '2024-02-29', V = 'x', O = x'00', X = 'y', Y = x'00' WHERE ID = 1");
        sql(net.app("B"), "DELETE FROM T WHERE ID = 4");
        check(4);
    }
    std::cout << "[PASS] values of every type, one by one and in batches\n";
}

void test_conflicts(const Env& env) {
    Net net;
    net.add(env, "A", kShop);
    net.add(env, "B", kShop);
    net.start({link("A", "B"), link("B", "A")});
    sql(net.app("A"), "INSERT INTO CUSTOMER VALUES (1, 'Ana', 'Rosario', NULL)");
    net.settle();

    // Both edit the same row without knowing about each other: the last one stays, in both nodes.
    sql(net.app("A"), "UPDATE CUSTOMER SET CITY = 'desde A' WHERE ID = 1");
    wait_ms(20);
    sql(net.app("B"), "UPDATE CUSTOMER SET CITY = 'desde B', NOTES = 'larga' WHERE ID = 1");
    net.settle();
    net.check_equal(kShopQueries);
    REQUIRE_EQ(table(net.app("A"), "SELECT CITY FROM CUSTOMER"), std::string("desde B\n"));
    REQUIRE_EQ(net.conflicts("A"), 1); // the one that lost was made in A
    REQUIRE_EQ(net.conflicts("B"), 0);
    const auto lost = rows(net.app("A"), "SELECT LOST_ROW, STATUS FROM REPL_CONFLICT");
    const auto values = row_from_json(std::string(lost[0][0].bytes_val.begin(), lost[0][0].bytes_val.end()));
    std::map<std::string, ColumnValue> by_name(values.begin(), values.end());
    REQUIRE_EQ(by_name.at("CITY").str_val, std::string("desde A"));
    REQUIRE(by_name.at("NOTES").is_null());

    // Editing after having received the other's change is not a conflict.
    sql(net.app("A"), "UPDATE CUSTOMER SET CITY = 'A de nuevo' WHERE ID = 1");
    net.settle();
    sql(net.app("B"), "UPDATE CUSTOMER SET CITY = 'B de nuevo' WHERE ID = 1");
    net.settle();
    net.check_equal(kShopQueries);
    REQUIRE_EQ(net.conflicts("A") + net.conflicts("B"), 1);

    // A deletion against a later edit: the row stays. And the other way round.
    sql(net.app("A"), "DELETE FROM CUSTOMER WHERE ID = 1");
    wait_ms(20);
    sql(net.app("B"), "UPDATE CUSTOMER SET CITY = 'sigue' WHERE ID = 1");
    net.settle();
    net.check_equal(kShopQueries);
    REQUIRE_EQ(table(net.app("A"), "SELECT CITY FROM CUSTOMER"), std::string("sigue\n"));
    REQUIRE(rows(net.app("A"), "SELECT LOST_ROW FROM REPL_CONFLICT ORDER BY ID DESC")[0][0].is_null());
    sql(net.app("B"), "UPDATE CUSTOMER SET CITY = 'se pierde' WHERE ID = 1");
    wait_ms(20);
    sql(net.app("A"), "DELETE FROM CUSTOMER WHERE ID = 1");
    net.settle();
    net.check_equal(kShopQueries);
    REQUIRE_EQ(number(net.app("B"), "SELECT COUNT(*) FROM CUSTOMER"), 0);
    REQUIRE_EQ(net.conflicts("B"), 1);
    std::cout << "[PASS] the last edit stays everywhere and the lost one is kept\n";
}

void test_three_nodes(const Env& env) {
    // A line: what A writes reaches C through B.
    Net net;
    for (const char* id : {"A", "B", "C"}) net.add(env, id, kShop);
    net.start({link("A", "B"), link("B", "A"), link("B", "C"), link("C", "B")});
    sql(net.app("A"), "INSERT INTO CUSTOMER VALUES (1, 'Ana', 'Rosario', NULL)");
    sql(net.app("C"), "INSERT INTO CUSTOMER VALUES (2, 'Caro', 'Salta', NULL)");
    net.settle();
    net.check_equal(kShopQueries);
    REQUIRE_EQ(number(net.app("C"), "SELECT COUNT(*) FROM CUSTOMER"), 2);
    for (const char* id : {"A", "B", "C"}) {
        sql(net.app(id), std::string("UPDATE CUSTOMER SET CITY = 'desde ") + id + "' WHERE ID = 1");
        wait_ms(5);
    }
    net.settle();
    net.check_equal(kShopQueries);
    REQUIRE_EQ(table(net.app("A"), "SELECT CITY FROM CUSTOMER WHERE ID = 1"), std::string("desde C\n"));
    std::cout << "[PASS] three nodes in a line end up equal\n";
}

void test_foreign_keys(const Env& env) {
    Net net;
    std::vector<std::string> ddl = kShop;
    ddl.push_back("CREATE TABLE NODE_TREE (ID INTEGER NOT NULL PRIMARY KEY, PARENT INTEGER REFERENCES NODE_TREE (ID), NAME VARCHAR(20))");
    net.add(env, "A", ddl);
    net.add(env, "B", ddl);
    std::vector<std::string> queries = kShopQueries;
    queries.push_back("SELECT * FROM NODE_TREE ORDER BY ID");
    // The customer was there before the installation, so it has no version and nobody sends it.
    sql(net.app("A"), "INSERT INTO CUSTOMER VALUES (7, 'Previo', NULL, NULL)");
    sql(net.app("A"), "EXECUTE BLOCK AS DECLARE I INTEGER = 1000; BEGIN WHILE (I < 1300) DO BEGIN INSERT INTO CUSTOMER VALUES (:I, 'Previo', NULL, NULL); I = I + 1; END END");
    net.start({link("A", "B"), link("B", "A")});
    sql(net.app("A"), "INSERT INTO INVOICE VALUES (70, 7, 1)");
    sql(net.app("A"), "INSERT INTO ITEM VALUES (70, 1, 'A', 1)");
    // Rows that refer to others of their own table with a greater key.
    sql(net.app("A"), "INSERT INTO NODE_TREE VALUES (9, NULL, 'raiz')");
    sql(net.app("A"), "INSERT INTO NODE_TREE VALUES (5, 9, 'medio')");
    sql(net.app("A"), "INSERT INTO NODE_TREE VALUES (1, 5, 'hoja')");
    net.seal();
    const auto r = net("A-B").cycle.run();
    REQUIRE_EQ(r.failed + r.deferred, 0);
    REQUIRE_EQ(r.parents, 1);
    REQUIRE_EQ(table(net.app("B"), "SELECT NAME FROM CUSTOMER"), std::string("Previo\n"));
    // Many in the same batch: Firebird only gives the details of the first errors.
    sql(net.app("A"), "INSERT INTO INVOICE SELECT ID, ID, 1 FROM CUSTOMER WHERE ID >= 1000");
    net.seal();
    const auto many = net("A-B").cycle.run();
    REQUIRE_EQ(many.failed + many.deferred, 0);
    REQUIRE_EQ(many.parents, 300);
    net.settle();
    for (const auto& q : queries) REQUIRE_EQ(table(net.app("A"), q), table(net.app("B"), q));

    // A tree is deleted from the leaves up, whatever the order of its keys.
    sql(net.app("B"), "DELETE FROM NODE_TREE WHERE ID = 1");
    sql(net.app("B"), "DELETE FROM NODE_TREE WHERE ID = 5");
    sql(net.app("B"), "DELETE FROM NODE_TREE WHERE ID = 9");
    net.settle();
    REQUIRE_EQ(number(net.app("A"), "SELECT COUNT(*) FROM NODE_TREE"), 0);

    // A deletes a customer while B gives it an invoice: the deletion cannot be applied in B, the customer comes back.
    sql(net.app("A"), "INSERT INTO CUSTOMER VALUES (8, 'Vuelve', NULL, NULL)");
    net.settle();
    sql(net.app("A"), "DELETE FROM CUSTOMER WHERE ID = 8");
    sql(net.app("B"), "INSERT INTO INVOICE VALUES (80, 8, 5)");
    for (int i = 0; i < 12; ++i) {
        net.settle();
        for (const char* id : {"A", "B"}) sql(net.app(id), "UPDATE REPL_OWED SET NEXT_MS = 0");
    }
    net.settle();
    for (const auto& q : queries) REQUIRE_EQ(table(net.app("A"), q), table(net.app("B"), q));
    REQUIRE_EQ(table(net.app("A"), "SELECT NAME FROM CUSTOMER WHERE ID = 8"), std::string("Vuelve\n"));
    REQUIRE_EQ(net.owed(), 0);

    // The same when B had also edited the customer. Its edit would have lost, but the row stays: there is no conflict.
    sql(net.app("A"), "INSERT INTO CUSTOMER VALUES (9, 'Queda', NULL, NULL)");
    net.settle();
    const int64_t conflicts = net.conflicts("A") + net.conflicts("B");
    sql(net.app("B"), "UPDATE CUSTOMER SET CITY = 'de B' WHERE ID = 9");
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    sql(net.app("A"), "DELETE FROM CUSTOMER WHERE ID = 9");
    sql(net.app("B"), "INSERT INTO INVOICE VALUES (90, 9, 5)");
    for (int i = 0; i < 12; ++i) {
        net.settle();
        for (const char* id : {"A", "B"}) sql(net.app(id), "UPDATE REPL_OWED SET NEXT_MS = 0");
    }
    net.settle();
    for (const auto& q : queries) REQUIRE_EQ(table(net.app("A"), q), table(net.app("B"), q));
    REQUIRE_EQ(table(net.app("A"), "SELECT CITY FROM CUSTOMER WHERE ID = 9"), std::string("de B\n"));
    REQUIRE_EQ(net.owed(), 0);
    REQUIRE_EQ(net.conflicts("A") + net.conflicts("B"), conflicts);
    std::cout << "[PASS] foreign keys: missing parents, trees and a parent deleted while it gets children\n";
}

void test_unique_values(const Env& env) {
    Net net;
    const std::vector<std::string> ddl = {"CREATE TABLE SEAT (ID INTEGER NOT NULL PRIMARY KEY, PLACE VARCHAR(5) UNIQUE, NAME VARCHAR(20))"};
    const std::vector<std::string> queries = {"SELECT * FROM SEAT ORDER BY ID"};
    net.add(env, "A", ddl);
    net.add(env, "B", ddl);
    net.start({link("A", "B"), link("B", "A")});
    sql(net.app("A"), "INSERT INTO SEAT VALUES (1, 'P1', 'uno')");
    sql(net.app("A"), "INSERT INTO SEAT VALUES (2, 'P2', 'dos')");
    sql(net.app("A"), "INSERT INTO SEAT VALUES (3, 'P3', 'tres')");
    net.settle();
    // They exchange their places: applied one by one, any order breaks the unique index.
    sql(net.app("A"), "UPDATE SEAT SET PLACE = NULL WHERE ID = 1");
    sql(net.app("A"), "UPDATE SEAT SET PLACE = 'P1' WHERE ID = 2");
    sql(net.app("A"), "UPDATE SEAT SET PLACE = 'P2' WHERE ID = 3");
    sql(net.app("A"), "UPDATE SEAT SET PLACE = 'P3' WHERE ID = 1");
    net.settle();
    net.check_equal(queries);
    REQUIRE_EQ(table(net.app("B"), "SELECT ID, PLACE FROM SEAT ORDER BY ID"), std::string("1|P3\n2|P1\n3|P2\n"));
    REQUIRE_EQ(net.owed(), 0);
    REQUIRE_EQ(net.conflicts("A") + net.conflicts("B"), 0);

    // Each side takes the same place for a different row: that has no solution, so it is reported and the rest goes on.
    sql(net.app("A"), "INSERT INTO SEAT VALUES (10, 'P9', 'A')");
    sql(net.app("B"), "INSERT INTO SEAT VALUES (11, 'P9', 'B')");
    sql(net.app("A"), "INSERT INTO SEAT VALUES (12, 'P12', 'ok')");
    net.settle();
    REQUIRE_EQ(number(net.app("B"), "SELECT COUNT(*) FROM SEAT WHERE ID = 12"), 1);
    REQUIRE_EQ(net.owed(), 2);
    REQUIRE(number(net.app("B"), "SELECT ERROR_CODE FROM REPL_OWED") > 0);
    // Somebody fixes it.
    sql(net.app("B"), "UPDATE SEAT SET PLACE = 'P11' WHERE ID = 11");
    for (const char* id : {"A", "B"}) sql(net.app(id), "UPDATE REPL_OWED SET NEXT_MS = 0");
    net.settle();
    for (const char* id : {"A", "B"}) sql(net.app(id), "UPDATE REPL_OWED SET NEXT_MS = 0");
    net.settle();
    net.check_equal(queries);
    REQUIRE_EQ(net.owed(), 0);
    std::cout << "[PASS] unique values that move between rows, and a duplicate that somebody has to fix\n";
}

void test_busy_rows(const Env& env) {
    Net net;
    net.add(env, "A", kShop);
    net.add(env, "B", kShop);
    net.start({link("A", "B"), link("B", "A")});
    for (int i = 1; i <= 5; ++i) sql(net.app("A"), "INSERT INTO CUSTOMER VALUES (" + std::to_string(i) + ", 'n', 'c', NULL)");
    net.settle();

    // The application of B is editing a row when a change for it arrives.
    auto tx = net.app("B").start_transaction(false);
    net.app("B").execute_in_tx(*tx, "UPDATE CUSTOMER SET NAME = 'B' WHERE ID = 1");
    wait_ms(20);
    sql(net.app("A"), "UPDATE CUSTOMER SET NAME = 'A'");
    net.seal();
    const auto r = net("A-B").cycle.run();
    REQUIRE_EQ(r.applied, 4);
    REQUIRE_EQ(r.deferred, 1);
    REQUIRE_EQ(r.failed, 0);
    tx->commit();
    wait_ms(300);
    net.settle();
    net.check_equal(kShopQueries);
    REQUIRE_EQ(table(net.app("B"), "SELECT NAME FROM CUSTOMER WHERE ID = 1"), std::string("A\n"));
    REQUIRE_EQ(net.conflicts("B"), 1);

    // An edit committed between the comparison and the write is not overwritten without comparing it.
    sql(net.app("A"), "UPDATE CUSTOMER SET NAME = 'viejo' WHERE ID = 2");
    net.seal();
    wait_ms(20);
    int calls = 0;
    net("A-B").cycle.before_write = [&] {
        if (calls++ == 0) sql(net.app("B"), "UPDATE CUSTOMER SET NAME = 'nuevo' WHERE ID = 2");
    };
    net("A-B").cycle.run();
    net("A-B").cycle.before_write = nullptr;
    REQUIRE(calls > 1);
    REQUIRE_EQ(table(net.app("B"), "SELECT NAME FROM CUSTOMER WHERE ID = 2"), std::string("nuevo\n"));
    wait_ms(300);
    net.settle();
    net.check_equal(kShopQueries);
    REQUIRE_EQ(table(net.app("A"), "SELECT NAME FROM CUSTOMER WHERE ID = 2"), std::string("nuevo\n"));
    std::cout << "[PASS] rows that the application is using are left for later, never overwritten blindly\n";
}

void test_effects_of_triggers(const Env& env) {
    // Applying an invoice fires a trigger of the target that writes another table, and deleting it cascades.
    Net net;
    const std::vector<std::string> ddl = {
        "CREATE TABLE DOC (ID INTEGER NOT NULL PRIMARY KEY, TOTAL INTEGER)",
        "CREATE TABLE PART (ID INTEGER NOT NULL PRIMARY KEY, DOC_ID INTEGER REFERENCES DOC (ID) ON DELETE CASCADE)",
        "CREATE TABLE LOG_LINE (ID INTEGER NOT NULL PRIMARY KEY, WHAT VARCHAR(20))",
    };
    net.add(env, "A", ddl);
    net.add(env, "B", ddl);
    sql(net.app("B"), "CREATE TRIGGER DOC_LOG FOR DOC ACTIVE AFTER INSERT AS BEGIN INSERT INTO LOG_LINE VALUES (NEW.ID, 'visto en B'); END");
    net.start({link("A", "B"), link("B", "A")});
    sql(net.app("A"), "INSERT INTO DOC VALUES (1, 5)");
    sql(net.app("A"), "INSERT INTO PART VALUES (1, 1)");
    net.settle();
    REQUIRE_EQ(table(net.app("A"), "SELECT * FROM LOG_LINE"), std::string("1|visto en B\n"));
    // B has a part that A does not know yet; the deletion of the document takes it along, and that reaches A too.
    sql(net.app("B"), "INSERT INTO PART VALUES (2, 1)");
    sql(net.app("A"), "DELETE FROM DOC");
    net.seal();
    net("A-B").cycle.run();
    REQUIRE_EQ(number(net.app("B"), "SELECT COUNT(*) FROM PART"), 0);
    net.settle();
    for (int i = 0; i < 8; ++i) {
        for (const char* id : {"A", "B"}) sql(net.app(id), "UPDATE REPL_OWED SET NEXT_MS = 0");
        net.settle();
    }
    REQUIRE_EQ(net.owed(), 0);
    net.check_equal({"SELECT * FROM DOC", "SELECT * FROM PART", "SELECT * FROM LOG_LINE"});
    std::cout << "[PASS] what triggers and cascades do in the target travels as any other change\n";
}

void test_one_way(const Env& env) {
    Net net;
    net.add(env, "A", kShop);
    net.add(env, "B", kShop);
    LinkConfig out = link("A", "B");
    TableRule only;
    only.source_table = "CUSTOMER";
    only.conflict = ConflictPolicy::OneWay;
    TableRule invoice;
    invoice.source_table = "INVOICE";
    out.tables = {only, invoice};
    LinkConfig back = link("B", "A");
    back.tables = {[] { TableRule r; r.source_table = "CUSTOMER"; return r; }(), invoice};
    net.start({out, back});
    REQUIRE_EQ(net("B-A").cycle.plan().tables.size(), size_t{1});

    sql(net.app("A"), "INSERT INTO CUSTOMER VALUES (1, 'Ana', 'Rosario', NULL)");
    net.settle();
    wait_ms(20);
    // The target edits what it should only receive: it goes back to what the source says.
    sql(net.app("B"), "UPDATE CUSTOMER SET NAME = 'cambiado' WHERE ID = 1");
    sql(net.app("B"), "INSERT INTO CUSTOMER VALUES (2, 'local', NULL, NULL)");
    net.settle();
    REQUIRE_EQ(table(net.app("B"), "SELECT ID, NAME FROM CUSTOMER"), std::string("1|Ana\n"));
    REQUIRE_EQ(table(net.app("A"), "SELECT ID, NAME FROM CUSTOMER"), std::string("1|Ana\n"));
    REQUIRE(net.conflicts("B") >= 1);
    std::cout << "[PASS] one_way: the source always wins\n";
}

void test_mapping_and_charsets(const Env& env) {
    // Names, columns, charsets and key types that differ between nodes.
    Net net;
    net.add(env, "A", {"CREATE TABLE ARTICLE (CODE VARCHAR(10) CHARACTER SET WIN1252 NOT NULL PRIMARY KEY, NAME VARCHAR(40), PRICE NUMERIC(9,2), OWN INTEGER)"}, "WIN1252");
    net.add(env, "B", {"CREATE TABLE PRODUCT (SKU VARCHAR(20) CHARACTER SET UTF8 NOT NULL PRIMARY KEY, DESCR VARCHAR(60), PRICE NUMERIC(15,2), OTHER INTEGER)"}, "UTF8");
    TableRule go;
    go.source_table = "ARTICLE";
    go.target_table = "PRODUCT";
    go.columns = {"CODE", "NAME", "PRICE"};
    go.column_map = {{"CODE", "SKU"}, {"NAME", "DESCR"}};
    TableRule come;
    come.source_table = "PRODUCT";
    come.target_table = "ARTICLE";
    come.columns = {"SKU", "DESCR", "PRICE"};
    come.column_map = {{"SKU", "CODE"}, {"DESCR", "NAME"}};
    LinkConfig ab = link("A", "B"), ba = link("B", "A");
    ab.tables = {go};
    ba.tables = {come};
    net.start({ab, ba});
    sql(net.app("A"), "INSERT INTO ARTICLE VALUES ('Ñ|1', 'Año', 1.5, 77)");
    sql(net.app("B"), "INSERT INTO PRODUCT VALUES ('É2', 'Café', 2.5, 88)");
    net.settle();
    const std::string expected = table(net.app("A"), "SELECT CODE, NAME, PRICE FROM ARTICLE ORDER BY PRICE");
    REQUIRE_EQ(expected, table(net.app("B"), "SELECT SKU, DESCR, PRICE FROM PRODUCT ORDER BY PRICE"));
    REQUIRE_EQ(number(net.app("A"), "SELECT COUNT(*) FROM ARTICLE"), 2);
    // A column that does not travel changes: nothing to send.
    sql(net.app("A"), "UPDATE ARTICLE SET OWN = 78");
    REQUIRE_EQ(net["A"].seal().keys, 0);
    sql(net.app("B"), "DELETE FROM PRODUCT WHERE PRICE = 1.5");
    sql(net.app("B"), "UPDATE PRODUCT SET DESCR = 'Té' WHERE PRICE = 2.5");
    net.settle();
    REQUIRE_EQ(table(net.app("A"), "SELECT CODE, NAME, PRICE FROM ARTICLE"), table(net.app("B"), "SELECT SKU, DESCR, PRICE FROM PRODUCT"));
    REQUIRE_EQ(net.owed(), 0);
    std::cout << "[PASS] other names, columns, charsets and key types in each node\n";
}

// Keys that contain the characters that separate their parts, that look alike, or that two charsets write differently.
void test_difficult_keys(const Env& env) {
    Net net;
    auto ddl = [](const std::string& charset, const std::string& big, const std::string& small) {
        return std::vector<std::string>{
            "CREATE TABLE PARTS (A " + big + " NOT NULL, B " + small + " NOT NULL, C VARCHAR(20) CHARACTER SET " + charset + " NOT NULL, V INTEGER, PRIMARY KEY (A, B, C))",
            "CREATE TABLE UUIDS (U CHAR(16) CHARACTER SET OCTETS NOT NULL PRIMARY KEY, V INTEGER)",
            "CREATE TABLE DAYS (D DATE NOT NULL, N NUMERIC(10,2) NOT NULL, C CHAR(10) CHARACTER SET " + charset + " NOT NULL, V INTEGER, PRIMARY KEY (D, N, C))",
            "CREATE TABLE NOCASE (C VARCHAR(20) CHARACTER SET UTF8 NOT NULL COLLATE UNICODE_CI, V INTEGER, PRIMARY KEY (C))",
            "CREATE TABLE RAW_TEXT (C VARCHAR(20) CHARACTER SET NONE NOT NULL PRIMARY KEY, V INTEGER)"};
    };
    net.add(env, "A", ddl("WIN1252", "INTEGER", "SMALLINT"), "WIN1252");
    net.add(env, "B", ddl("UTF8", "BIGINT", "INTEGER"), "UTF8");
    net.start({link("A", "B"), link("B", "A")});
    auto& a = net.app("A");
    auto& b = net.app("B");
    for (const char* c : {R"(a|b)", R"(a\pb)", R"(a\|b)", R"(a\sb)", "", R"(\)", "|", "ñandú€"}) sql(a, std::string("INSERT INTO PARTS VALUES (1, 2, '") + c + "', 0)");
    for (const char* k : {"-2147483648, -32768, 'x'", "12, 3, '4'", "1, 23, '4'", "7, 7, 'fin   '"}) sql(a, std::string("INSERT INTO PARTS VALUES (") + k + ", 0)");
    for (const char* u : {"7C5C7C5C5C705C73000102030405F120", "7C5C7C5C5C705C73000102030405F100"}) sql(a, std::string("INSERT INTO UUIDS VALUES (x'") + u + "', 0)");
    sql(a, "INSERT INTO DAYS VALUES (DATE '2026-12-22', -0.50, 'ñ', 0)");
    sql(a, "INSERT INTO DAYS VALUES (DATE '2026-12-22', 0.50, 'ñ', 0)");
    sql(a, "INSERT INTO NOCASE VALUES ('ñoño', 0)");
    sql(a, "INSERT INTO RAW_TEXT VALUES (x'F1616E', 0)"); // these bytes are not valid UTF-8

    const std::vector<std::pair<std::string, int>> tables = {
        {"SELECT A, B, C || '.', V FROM PARTS ORDER BY A, B, CAST(C AS VARCHAR(20) CHARACTER SET UTF8) COLLATE UCS_BASIC", 12},
        {"SELECT U, V FROM UUIDS ORDER BY U", 2}, {"SELECT D, N, C, V FROM DAYS ORDER BY N", 2}, {"SELECT C, V FROM NOCASE", 1},
        {"SELECT CAST(C AS VARCHAR(20) CHARACTER SET OCTETS), V FROM RAW_TEXT", 1}};
    auto check = [&](bool gone = false) {
        net.settle();
        REQUIRE_EQ(net.owed(), 0);
        REQUIRE_EQ(net.conflicts("A") + net.conflicts("B"), 0);
        for (const auto& [q, count] : tables) {
            const std::string got = table(b, q);
            REQUIRE_EQ(got, table(a, q));
            REQUIRE_EQ(std::count(got.begin(), got.end(), '\n'), gone ? 0 : count);
        }
    };
    check();
    // The other node finds the same rows when it changes them.
    for (const char* t : {"PARTS", "UUIDS", "DAYS", "NOCASE", "RAW_TEXT"}) sql(b, std::string("UPDATE ") + t + " SET V = 1");
    check();
    REQUIRE_EQ(number(a, "SELECT (SELECT SUM(V) FROM PARTS) + (SELECT SUM(V) FROM UUIDS) + (SELECT SUM(V) FROM DAYS) + (SELECT SUM(V) FROM NOCASE)"
                         " + (SELECT SUM(V) FROM RAW_TEXT) FROM RDB$DATABASE"), 18);
    sql(a, "UPDATE NOCASE SET C = 'ÑOÑO'"); // the same key for Firebird, written in another way
    check();
    REQUIRE_EQ(table(b, "SELECT C FROM NOCASE"), std::string("ÑOÑO\n"));
    // Of a deleted row only the key is left.
    for (const char* t : {"PARTS", "UUIDS", "DAYS", "NOCASE", "RAW_TEXT"}) sql(a, std::string("DELETE FROM ") + t);
    check(true);
    std::cout << "[PASS] keys with separators, escapes, binary values, other charsets and collations\n";
}

// For some collations a letter with an accent is the same as without it, so both are the same key.
void test_accents_in_keys(const Env& env) {
    Net net;
    const std::vector<std::string> ddl = {
        "CREATE TABLE U (C VARCHAR(20) CHARACTER SET UTF8 NOT NULL COLLATE UNICODE_CI_AI, N INTEGER NOT NULL, V INTEGER, PRIMARY KEY (C, N))",
        "CREATE TABLE I (C VARCHAR(20) CHARACTER SET ISO8859_1 NOT NULL PRIMARY KEY COLLATE ES_ES_CI_AI, V INTEGER)",
        "CREATE TABLE MIXED (C VARCHAR(20) CHARACTER SET UTF8 NOT NULL PRIMARY KEY COLLATE UNICODE_CI_AI, V INTEGER)"};
    auto plain = ddl;
    plain.back() = "CREATE TABLE MIXED (C VARCHAR(20) CHARACTER SET UTF8 NOT NULL PRIMARY KEY, V INTEGER)";
    net.add(env, "A", ddl);
    net.add(env, "B", plain);
    auto& a = net.app("A");
    auto& b = net.app("B");
    const bool spanish = a.engine_major() >= 4; // the Firebird 3 package has no rules for each language
    for (FbConnection* node : {&a, &b}) {
        sql(*node, std::string("CREATE COLLATION SPANISH FOR UTF8 FROM UNICODE CASE INSENSITIVE ACCENT INSENSITIVE") + (spanish ? " 'LOCALE=es_ES'" : ""));
        sql(*node, "CREATE TABLE S (C VARCHAR(20) CHARACTER SET UTF8 NOT NULL PRIMARY KEY COLLATE SPANISH, V INTEGER)");
    }
    net.start({link("A", "B"), link("B", "A")});
    const std::vector<std::string> tables = {"SELECT C, N, V FROM U ORDER BY N, V", "SELECT C, V FROM I ORDER BY V", "SELECT C, V FROM S ORDER BY V"};
    auto check = [&](int64_t conflicts) {
        net.settle();
        REQUIRE_EQ(net.owed(), 0);
        for (const auto& q : tables) REQUIRE_EQ(table(b, q), table(a, q));
        REQUIRE_EQ(net.conflicts("A") + net.conflicts("B"), conflicts);
    };
    sql(a, "INSERT INTO U VALUES ('Camión', 1, 1)");
    sql(a, "INSERT INTO U VALUES ('Łódź Đ', 2, 2)");
    sql(a, "INSERT INTO U VALUES ('m²', 3, 3)");
    // Different rows for their collations, and they have to be so for us.
    sql(a, "INSERT INTO I VALUES ('AE', 1)");
    sql(a, "INSERT INTO I VALUES ('Æ', 2)");
    sql(a, "INSERT INTO I VALUES ('Año', 3)");
    if (spanish) sql(a, "INSERT INTO S VALUES ('CANA', 1)");
    sql(a, "INSERT INTO S VALUES ('CAÑA', 2)");
    sql(a, "INSERT INTO MIXED VALUES ('x', 1)");
    check(0);
    REQUIRE_EQ(number(b, "SELECT (SELECT COUNT(*) FROM U) + (SELECT COUNT(*) FROM I) + (SELECT COUNT(*) FROM S) FROM RDB$DATABASE"), spanish ? 8 : 7);
    REQUIRE_EQ(number(b, "SELECT COUNT(*) FROM MIXED"), 0); // its key means one thing here and another there: it does not replicate

    // The same key written in another way is the same row, whoever writes it.
    sql(b, "UPDATE U SET C = 'CAMION', V = 10 WHERE N = 1");
    sql(b, "UPDATE I SET C = 'ANO' WHERE V = 3");
    sql(b, "UPDATE S SET C = 'Caña' WHERE V = 2");
    check(0);
    REQUIRE_EQ(number(a, "SELECT COUNT(*) FROM REPL_VERSION WHERE K STARTING WITH 'CAMION'"), 1);
    // These are the same for Firebird but not for us: the row must survive the change of key.
    sql(a, "UPDATE U SET C = 'M2' WHERE N = 3");
    check(0);
    REQUIRE_EQ(table(b, "SELECT C FROM U WHERE N = 3"), std::string("M2\n"));
    // Two nodes that create the same key at the same time: one of them wins.
    sql(a, "INSERT INTO I VALUES ('Ólafur', 20)");
    sql(b, "INSERT INTO I VALUES ('OLAFUR', 21)");
    check(1);
    REQUIRE_EQ(number(a, "SELECT COUNT(*) FROM I WHERE V >= 20"), 1);
    sql(b, "DELETE FROM U");
    sql(b, "DELETE FROM I");
    sql(b, "DELETE FROM S");
    check(1);
    REQUIRE_EQ(number(a, "SELECT (SELECT COUNT(*) FROM U) + (SELECT COUNT(*) FROM I) + (SELECT COUNT(*) FROM S) FROM RDB$DATABASE"), 0);
    std::cout << "[PASS] keys whose collation ignores accents\n";
}

// Goes through the reconciliation that a pair needs before its links work.
bool sync_pair(Net& net, const std::string& id, PairSync::Report* report = nullptr) {
    Link& l = net(id);
    PairSync sync(net.cfg, l.cfg, l.src, l.dst, "UTF8");
    const bool ready = sync.ensure();
    if (report) *report = sync.report();
    return ready;
}

void test_initial_sync(const Env& env) {
    Net net;
    std::vector<std::string> ddl = kShop;
    ddl.push_back("CREATE TABLE NODE_TREE (ID INTEGER NOT NULL PRIMARY KEY, PARENT INTEGER REFERENCES NODE_TREE (ID), NAME VARCHAR(20))");
    std::vector<std::string> queries = kShopQueries;
    queries.push_back("SELECT * FROM NODE_TREE ORDER BY ID");
    net.add(env, "A", ddl);
    net.add(env, "B", ddl);
    auto& a = net.app("A");
    auto& b = net.app("B");
    sql(a, "EXECUTE BLOCK AS DECLARE I INTEGER = 1; BEGIN WHILE (I <= 3000) DO BEGIN "
           "INSERT INTO CUSTOMER VALUES (:I, 'n' || :I, 'c', IIF(:I < 20, 'nota ' || :I, NULL)); INSERT INTO INVOICE VALUES (:I, :I, :I); I = I + 1; END END");
    sql(a, "INSERT INTO NODE_TREE VALUES (1, NULL, 'hoja')"); // read before the one it refers to
    sql(a, "INSERT INTO NODE_TREE VALUES (9, NULL, 'raiz')");
    sql(a, "UPDATE NODE_TREE SET PARENT = 9 WHERE ID = 1");
    net.start({link("A", "B"), link("B", "A")});
    // Edited after the installation and before the copy: it has a version that B has to learn.
    sql(a, "UPDATE CUSTOMER SET CITY = 'editada' WHERE ID = 5");
    net.seal();
    // And this one has just been edited: the copy leaves it for the link.
    sql(a, "UPDATE CUSTOMER SET CITY = 'sin numerar' WHERE ID = 2999");

    PairSync::Report r;
    REQUIRE(sync_pair(net, "A-B", &r));
    REQUIRE_EQ(r.copied, 6001);
    REQUIRE_EQ(r.undecided, 0);
    REQUIRE_EQ(number(b, "SELECT COUNT(*) FROM REPL_CAPTURE"), 0); // what was copied is not a change of B
    net.settle();
    net.check_equal(queries);
    REQUIRE_EQ(number(b, "SELECT COUNT(*) FROM REPL_VERSION"), 3); // both edits, and the invoice that was brought apart
    REQUIRE(sync_pair(net, "A-B", &r)); // nothing else to do
    REQUIRE(sync_pair(net, "B-A", &r));
    REQUIRE_EQ(r.copied + r.decided, 0);

    // B edits the row that it received with a version. It is not a conflict: B had seen it.
    sql(b, "UPDATE CUSTOMER SET CITY = 'en B' WHERE ID = 5");
    net.settle();
    net.check_equal(queries);
    REQUIRE_EQ(net.conflicts("A") + net.conflicts("B"), 0);
    std::cout << "[PASS] a new node gets the whole contents, and keeps receiving changes\n";
}

// A big table whose rows refer to others of the same table that are read after them.
void test_big_tree(const Env& env) {
    Net net;
    for (const char* id : {"A", "B"}) net.add(env, id, {"CREATE TABLE NODE_TREE (ID INTEGER NOT NULL PRIMARY KEY, PARENT INTEGER REFERENCES NODE_TREE (ID))"});
    auto& a = net.app("A");
    sql(a, "EXECUTE BLOCK AS DECLARE I INTEGER = 1; BEGIN WHILE (I <= 3000) DO BEGIN INSERT INTO NODE_TREE VALUES (:I, NULL); I = I + 1; END END");
    sql(a, "UPDATE NODE_TREE SET PARENT = IIF(ID > 2900, ID + 1, 3000) WHERE ID < 3000"); // and a chain of 100
    net.start({link("A", "B"), link("B", "A")});
    struct Limit { size_t old = std::exchange(PairSync::max_rejected, 500); ~Limit() { PairSync::max_rejected = old; } } limit;
    PairSync::Report r;
    REQUIRE(sync_pair(net, "A-B", &r));
    REQUIRE_EQ(r.copied, 3000);
    REQUIRE_EQ(number(net.app("B"), "SELECT COUNT(*) FROM NODE_TREE"), 3000);
    REQUIRE_EQ(number(net.app("B"), "SELECT SUM(PARENT) FROM NODE_TREE"), number(a, "SELECT SUM(PARENT) FROM NODE_TREE"));
    REQUIRE_EQ(number(net.app("B"), "SELECT COUNT(*) FROM REPL_VERSION"), 0); // all of them were copied, none brought apart
    std::cout << "[PASS] a big table that refers to itself is copied\n";
}

void test_initial_sync_of_a_line(const Env& env) {
    // B and C meet while both are empty. What B gets from A later has to reach C.
    Net net;
    for (const char* id : {"A", "B", "C"}) net.add(env, id, kShop);
    for (int i = 1; i <= 50; ++i) sql(net.app("A"), "INSERT INTO CUSTOMER VALUES (" + std::to_string(i) + ", 'x', NULL, NULL)");
    net.start({link("A", "B"), link("B", "A"), link("B", "C"), link("C", "B")});
    REQUIRE(sync_pair(net, "B-C"));
    REQUIRE(!needs_another_look(net["B"].own, "B-C"));
    REQUIRE(sync_pair(net, "A-B"));
    REQUIRE(net("B-C").cycle.run().again);
    net.settle();
    REQUIRE_EQ(number(net.app("C"), "SELECT COUNT(*) FROM CUSTOMER"), 0);
    REQUIRE(sync_pair(net, "C-B")); // either of the two links notices
    net.settle();
    net.check_equal(kShopQueries);
    REQUIRE_EQ(number(net.app("C"), "SELECT COUNT(*) FROM CUSTOMER"), 50);
    REQUIRE(!net("B-C").cycle.run().again);
    REQUIRE(sync_pair(net, "A-B"));
    REQUIRE(!needs_another_look(net["B"].own, "B-A"));
    std::cout << "[PASS] what a node gets in its initial copy goes on to the others\n";
}

void test_initial_differences(const Env& env) {
    auto fill = [&](Net& net) {
        net.add(env, "A", kShop);
        net.add(env, "B", kShop);
        for (const char* id : {"A", "B"}) {
            for (int i = 1; i <= 5; ++i) sql(net.app(id), "INSERT INTO CUSTOMER VALUES (" + std::to_string(i) + ", 'igual', 'c', NULL)");
        }
        sql(net.app("A"), "INSERT INTO CUSTOMER VALUES (10, 'solo A', NULL, NULL)");
        sql(net.app("B"), "INSERT INTO CUSTOMER VALUES (11, 'solo B', NULL, NULL)");
        sql(net.app("B"), "INSERT INTO INVOICE VALUES (1, 11, 5)");
        sql(net.app("A"), "UPDATE CUSTOMER SET NAME = 'de A' WHERE ID = 3");
        sql(net.app("B"), "UPDATE CUSTOMER SET NAME = 'de B' WHERE ID = 3");
        net.start({link("A", "B"), link("B", "A")});
        // This one has a version, so there is no doubt about it.
        sql(net.app("B"), "UPDATE CUSTOMER SET NAME = 'editada' WHERE ID = 4");
        net.seal();
    };
    auto settle_owed = [](Net& net) {
        for (int i = 0; i < 10; ++i) {
            net.settle();
            for (const char* id : {"A", "B"}) sql(net.app(id), "UPDATE REPL_OWED SET NEXT_MS = 0");
        }
        net.settle();
        REQUIRE_EQ(net.owed(), 0);
    };
    {
        Net net;
        fill(net);
        PairSync::Report r;
        REQUIRE(!sync_pair(net, "A-B", &r));
        REQUIRE_EQ(r.undecided, 3);
        REQUIRE_EQ(table(net.app("B"), "SELECT STATE FROM REPL_CURSOR"), std::string("W\n"));
        REQUIRE_EQ(table(net.app("B"), "SELECT NAME FROM CUSTOMER WHERE ID = 3"), std::string("de B\n")); // nothing was touched
        REQUIRE(!sync_pair(net, "B-A"));
        // The operator chooses to keep the rows of both.
        sql(net.app("B"), "UPDATE REPL_CURSOR SET STATE = 'M'");
        REQUIRE(sync_pair(net, "B-A"));
        settle_owed(net);
        net.check_equal(kShopQueries);
        REQUIRE_EQ(table(net.app("A"), "SELECT ID, NAME FROM CUSTOMER WHERE ID > 2 ORDER BY ID"),
                   std::string("3|de A\n4|editada\n5|igual\n10|solo A\n11|solo B\n"));
    }
    {
        Net net;
        fill(net);
        net.cfg.links[0].initial_sync = InitialSync::Replica;
        REQUIRE(sync_pair(net, "B-A")); // whichever link starts first
        settle_owed(net);
        net.check_equal(kShopQueries);
        REQUIRE_EQ(table(net.app("B"), "SELECT ID, NAME FROM CUSTOMER WHERE ID > 2 ORDER BY ID"),
                   std::string("3|de A\n4|editada\n5|igual\n10|solo A\n"));
        REQUIRE_EQ(number(net.app("B"), "SELECT COUNT(*) FROM INVOICE"), 0);
    }
    std::cout << "[PASS] nodes that differ at the start: ask, merge, or copy the source\n";
}

// Writes to a table without PetrelMesh noticing.
void behind_the_back(FbConnection& c, const std::string& name, const std::vector<std::string>& statements) {
    auto tx = c.start_transaction(false);
    c.execute_in_tx(*tx, "EXECUTE BLOCK AS BEGIN RDB$SET_CONTEXT('USER_TRANSACTION', 'PM_LOAD', (SELECT T FROM REPL_TABLE WHERE NAME = '" + name + "')); END");
    for (const auto& st : statements) c.execute_in_tx(*tx, st);
    tx->commit();
}

// The state of a node, table by table, to go back to it.
struct Backup {
    Net& net;
    std::string id;
    std::vector<std::string> tables = {"CUSTOMER", "REPL_NODE", "REPL_VERSION", "REPL_SEAL", "REPL_CURSOR", "REPL_OWED", "REPL_ACK"};

    Backup(Net& n, const std::string& node) : net(n), id(node) {
        auto& b = net.app(id);
        for (const auto& t : tables) {
            std::string types, columns;
            for (const auto& c : rows(b, "SELECT TRIM(R.RDB$FIELD_NAME), F.RDB$FIELD_TYPE, F.RDB$CHARACTER_LENGTH, TRIM(C.RDB$CHARACTER_SET_NAME)"
                                         " FROM RDB$RELATION_FIELDS R JOIN RDB$FIELDS F ON F.RDB$FIELD_NAME = R.RDB$FIELD_SOURCE"
                                         " LEFT JOIN RDB$CHARACTER_SETS C ON C.RDB$CHARACTER_SET_ID = F.RDB$CHARACTER_SET_ID"
                                         " WHERE R.RDB$RELATION_NAME = '" + t + "' ORDER BY R.RDB$FIELD_POSITION")) {
                const int type = static_cast<int>(c[1].int_val);
                columns += (columns.empty() ? "" : ", ") + c[0].str_val;
                types += (types.empty() ? "" : ", ") + c[0].str_val +
                         (type == 261 ? " BLOB SUB_TYPE TEXT" : type == 14 || type == 37 ? " VARCHAR(" + std::to_string(c[2].int_val) + ") CHARACTER SET " + c[3].str_val : " BIGINT");
            }
            sql(b, "CREATE TABLE BK_" + t + " (" + types + ")");
            sql(b, "INSERT INTO BK_" + t + " SELECT " + columns + " FROM " + t);
        }
    }
    void restore() {
        for (auto& l : net.links) { l->src.disconnect(); l->dst.disconnect(); }
        net[id].own.disconnect();
        std::vector<std::string> statements = {"DELETE FROM REPL_CAPTURE"};
        for (const auto& t : tables) {
            statements.push_back("DELETE FROM " + t);
            statements.push_back("INSERT INTO " + t + " SELECT * FROM BK_" + t);
        }
        behind_the_back(net.app(id), "CUSTOMER", statements);
        net[id].own.conn().connect(net[id].cfg);
        for (auto& l : net.links) {
            l->src.conn().connect(net[l->cfg.source].cfg);
            l->dst.conn().connect(net[l->cfg.target].cfg);
        }
    }
};

void test_restored_backup(const Env& env) {
    Net net;
    for (const char* id : {"A", "B", "C"}) net.add(env, id, kShop);
    net.start({link("A", "B"), link("B", "A"), link("B", "C"), link("C", "B")});
    for (int i = 1; i <= 6; ++i) sql(net.app("A"), "INSERT INTO CUSTOMER VALUES (" + std::to_string(i) + ", 'inicial', NULL, NULL)");
    REQUIRE(sync_pair(net, "A-B"));
    net.settle();
    REQUIRE(sync_pair(net, "B-C"));
    net.settle();
    net.check_equal(kShopQueries);

    auto& b = net.app("B");
    Backup backup(net, "B");
    const int64_t identity = number(b, "SELECT NODE FROM REPL_NODE");

    // Life goes on: edits everywhere, one deletion, one row added in B.
    sql(net.app("A"), "UPDATE CUSTOMER SET NAME = 'A despues' WHERE ID = 1");
    sql(net.app("C"), "UPDATE CUSTOMER SET NAME = 'C despues' WHERE ID = 2");
    sql(b, "UPDATE CUSTOMER SET NAME = 'B despues' WHERE ID = 3");
    sql(b, "INSERT INTO CUSTOMER VALUES (7, 'nueva en B', NULL, NULL)");
    sql(net.app("A"), "DELETE FROM CUSTOMER WHERE ID = 4");
    net.settle();
    net.check_equal(kShopQueries);
    const std::string before = table(net.app("A"), "SELECT * FROM CUSTOMER ORDER BY ID");

    backup.restore();
    REQUIRE_EQ(table(b, "SELECT NAME FROM CUSTOMER WHERE ID = 3"), std::string("inicial\n"));
    sql(b, "UPDATE CUSTOMER SET NAME = 'B tras restaurar' WHERE ID = 5");
    net["B"].seal(); // it gives numbers that it had already given
    for (const char* id : {"A-B", "B-C"}) REQUIRE(sync_pair(net, id));
    REQUIRE(number(b, "SELECT NODE FROM REPL_NODE") != identity);
    net.settle();
    net.check_equal(kShopQueries);
    std::string expected = before;
    expected.replace(expected.find("5|inicial"), 9, "5|B tras restaurar");
    REQUIRE_EQ(table(b, "SELECT * FROM CUSTOMER ORDER BY ID"), expected);
    for (const char* id : {"A-B", "B-A", "B-C", "C-B"}) REQUIRE(sync_pair(net, id));

    // Restored again, right after having been reconciled. This time one row has something else that no version explains:
    // the others decide, and what B had is kept.
    backup.restore();
    behind_the_back(b, "CUSTOMER", {"UPDATE CUSTOMER SET NAME = 'a escondidas' WHERE ID = 6"});
    const int64_t kept = net.conflicts("B");
    for (const char* id : {"C-B", "B-A"}) REQUIRE(sync_pair(net, id));
    net.settle();
    net.check_equal(kShopQueries);
    REQUIRE_EQ(table(b, "SELECT * FROM CUSTOMER ORDER BY ID"), expected);
    REQUIRE_EQ(net.conflicts("B"), kept + 2); // once per neighbour
    REQUIRE(list_conflicts(net["B"].own, "B", false, 1, {})[0].lost_row.find("a escondidas") != std::string::npos);
    std::cout << "[PASS] a node restored from a backup recovers what it lost and loses nothing that others had\n";
}

// With no link back, only the count of reconciliations tells that the target went back to before the last one: it had
// already received as many batches as the source has.
void test_restored_target_of_one_link(const Env& env) {
    Net net;
    net.add(env, "A", kShop);
    net.add(env, "B", kShop);
    net.start({link("A", "B", ConflictPolicy::OneWay)});
    net.cfg.links[0].initial_sync = InitialSync::Replica;
    for (int i = 1; i <= 3; ++i) sql(net.app("A"), "INSERT INTO CUSTOMER VALUES (" + std::to_string(i) + ", 'de A', NULL, NULL)");
    REQUIRE(sync_pair(net, "A-B"));
    net.settle();
    net.check_equal({kShopQueries[0]});

    behind_the_back(net.app("B"), "CUSTOMER", {"UPDATE CUSTOMER SET NAME = 'distinta' WHERE ID = 2"});
    Backup backup(net, "B");
    request_sync(net.cfg, "A-B", InitialSync::Replica);
    REQUIRE(sync_pair(net, "A-B"));
    net.settle();
    REQUIRE_EQ(table(net.app("B"), "SELECT NAME FROM CUSTOMER WHERE ID = 2"), std::string("de A\n"));

    backup.restore();
    REQUIRE_EQ(table(net.app("B"), "SELECT NAME FROM CUSTOMER WHERE ID = 2"), std::string("distinta\n"));
    REQUIRE(sync_pair(net, "A-B"));
    net.settle();
    REQUIRE_EQ(table(net.app("B"), "SELECT NAME FROM CUSTOMER WHERE ID = 2"), std::string("de A\n"));
    std::cout << "[PASS] a target restored to before its last reconciliation is noticed without a link back\n";
}

void test_purge(const Env& env) {
    Net net;
    net.add(env, "A", kShop);
    net.add(env, "B", kShop);
    net.start({link("A", "B"), link("B", "A")});
    for (int i = 1; i <= 4; ++i) sql(net.app("A"), "INSERT INTO CUSTOMER VALUES (" + std::to_string(i) + ", 'x', NULL, NULL)");
    REQUIRE(sync_pair(net, "A-B"));
    net.settle();
    sql(net.app("A"), "DELETE FROM CUSTOMER WHERE ID = 1");
    net.settle();

    const auto connect = [](const NodeConfig& n, DbSession& s) { s.conn().connect(n); };
    // Everything happened 40 days ago.
    auto age = [&](const std::string& id) {
        const std::string back = std::to_string(40LL * 24 * 3600 * 1000);
        sql(net.app(id), "UPDATE REPL_VERSION SET VER = VER - " + back + " * 65536");
        sql(net.app(id), "UPDATE REPL_SEAL SET AT_MS = AT_MS - " + back);
    };
    NodePurge purge_a(net.cfg, "A", connect), purge_b(net.cfg, "B", connect);
    REQUIRE_EQ(purge_a.run(net["A"].own).versions, 0); // too recent
    age("A");
    age("B");

    // B has not confirmed the last batch: A keeps everything.
    sql(net.app("A"), "UPDATE CUSTOMER SET NAME = 'nuevo' WHERE ID = 2");
    net["A"].seal();
    NodePurge again(net.cfg, "A", connect);
    REQUIRE_EQ(again.run(net["A"].own).waiting_for, std::string("B"));
    REQUIRE_EQ(number(net.app("A"), "SELECT COUNT(*) FROM REPL_VERSION"), 4);
    net.settle();
    // Something of A is pending in B: that version stays, and with it all the rest of this check.
    sql(net.app("B"), "INSERT INTO REPL_OWED (L, T, K, TABLE_NAME, OWN_T, ATTEMPTS, NEXT_MS, SINCE_MS)"
                      " SELECT C.L, V.T, V.K, 'CUSTOMER', V.T, 1, 9999999999999, 0 FROM REPL_CURSOR C CROSS JOIN REPL_VERSION V WHERE V.K = '3'");
    REQUIRE_EQ(again.run(net["A"].own).versions, 2);
    REQUIRE_EQ(table(net.app("A"), "SELECT K FROM REPL_VERSION ORDER BY K"), std::string("2\n3\n"));
    REQUIRE(number(net.app("A"), "SELECT FLOOR_VER FROM REPL_NODE") > 0);
    sql(net.app("B"), "DELETE FROM REPL_OWED");
    REQUIRE_EQ(purge_b.run(net["B"].own).versions, 3);
    // The row that was deleted is inserted again: its version has to be above the one that was forgotten.
    sql(net.app("B"), "INSERT INTO CUSTOMER VALUES (1, 'otra vez', NULL, NULL)");
    net.settle();
    for (const auto& q : kShopQueries) REQUIRE_EQ(table(net.app("A"), q), table(net.app("B"), q));
    REQUIRE(sync_pair(net, "A-B"));

    // B says nothing for longer than A is willing to wait; A deletes a row and forgets it.
    sql(net.app("A"), "DELETE FROM CUSTOMER WHERE ID = 3");
    net["A"].seal();
    age("A");
    sql(net.app("A"), "UPDATE REPL_ACK SET AT_MS = 0");
    NodePurge last(net.cfg, "A", connect);
    REQUIRE(last.run(net["A"].own).versions >= 1);
    REQUIRE_EQ(number(net.app("A"), "SELECT SEAL FROM REPL_ACK"), -1);
    REQUIRE_EQ(number(net.app("B"), "SELECT COUNT(*) FROM CUSTOMER WHERE ID = 3"), 1);
    REQUIRE(sync_pair(net, "B-A")); // B comes back
    net.settle();
    for (const auto& q : kShopQueries) REQUIRE_EQ(table(net.app("A"), q), table(net.app("B"), q));
    REQUIRE_EQ(number(net.app("B"), "SELECT COUNT(*) FROM CUSTOMER WHERE ID = 3"), 0);
    std::cout << "[PASS] old versions are forgotten only when nobody needs them\n";
}

bool same(Net& net, const std::vector<std::string>& queries) {
    for (const auto& q : queries) {
        const std::string expected = table(net.nodes.begin()->second->app, q);
        for (auto& [id, n] : net.nodes) if (table(n->app, q) != expected) return false;
    }
    return true;
}

// The whole thing, as the service runs it.
void test_service(const Env& env) {
    Net net;
    for (const char* id : {"A", "B", "C"}) net.add(env, id, kShop);
    net.cfg.links = {link("A", "B"), link("B", "A"), link("B", "C"), link("C", "B")};
    for (auto& l : net.cfg.links) {
        l.poll_interval_ms = 200;
        l.exclude_tables = {"BANNED"};
    }
    sql(net.app("B"), "CREATE TABLE BANNED (WORD VARCHAR(40))");
    sql(net.app("B"), "ALTER TABLE CUSTOMER ADD CONSTRAINT NO_X CHECK (NOT EXISTS (SELECT 1 FROM BANNED WHERE WORD = NAME))");
    net.cfg.links[0].initial_sync = net.cfg.links[2].initial_sync = InitialSync::Merge;
    sql(net.app("A"), "INSERT INTO CUSTOMER VALUES (1, 'antes', 'en A', NULL)");
    sql(net.app("C"), "INSERT INTO CUSTOMER VALUES (2, 'antes', 'en C', NULL)");
    for (const auto& n : net.cfg.nodes) {
        const auto r = prepare_node(net.cfg, n);
        REQUIRE_EQ(r.triggers, 3);
        REQUIRE(r.problems.empty() && r.permissions.ok());
    }
    Coordinator service(net.cfg);
    REQUIRE_EQ(service.links().size(), size_t{4});
    REQUIRE_EQ(to_string(service.links()[0].state), std::string("STOPPED"));
    service.start();
    wait_until("the initial contents are everywhere", [&] { return same(net, kShopQueries) && number(net.app("B"), "SELECT COUNT(*) FROM CUSTOMER") == 2; });

    // Several applications write everywhere at once.
    std::vector<std::thread> people;
    for (int p = 0; p < 3; ++p) {
        people.emplace_back([&, p] {
            FbConnection c;
            c.connect(net.cfg.nodes[static_cast<size_t>(p)]);
            for (int i = 0; i < 150; ++i) {
                const std::string id = std::to_string(100 + p * 1000 + i), who = std::to_string(p);
                auto write = [&](const std::string& text) {
                    for (;;) {
                        try {
                            return sql(c, text);
                        } catch (const FbError& ex) {
                            if (ex.is_transient_lock_error()) continue; // somebody else is at the same row: try again
                            std::cerr << "FAILED: the application got " << ex.what() << "\n";
                            std::exit(1);
                        }
                    }
                };
                write("INSERT INTO CUSTOMER VALUES (" + id + ", 'n" + who + "', 'c', 'nota')");
                write("INSERT INTO INVOICE VALUES (" + id + ", " + id + ", 1.5)");
                write("UPDATE CUSTOMER SET CITY = 'p" + who + "_" + std::to_string(i) + "' WHERE ID = " + std::to_string(1 + i % 2));
                if (i % 10 == 0) write("DELETE FROM INVOICE WHERE ID = " + id);
            }
        });
    }
    for (auto& t : people) t.join();
    wait_until("everything written is everywhere", [&] {
        return same(net, kShopQueries) && number(net.app("A"), "SELECT COUNT(*) FROM CUSTOMER") == 452 &&
               number(net.app("A"), "SELECT COUNT(*) FROM INVOICE") == 405;
    });
    for (const auto& s : service.nodes()) REQUIRE(s.connected && s.sealed > 0 && s.last_error.empty());

    // Paused, it moves nothing; when it resumes, it catches up.
    REQUIRE(service.pause_link("A-B"));
    REQUIRE(!service.pause_link("no existe"));
    wait_ms(700);
    sql(net.app("A"), "UPDATE CUSTOMER SET NAME = 'pausado' WHERE ID = 1");
    wait_ms(700);
    REQUIRE(table(net.app("B"), "SELECT NAME FROM CUSTOMER WHERE ID = 1") != "pausado\n");
    REQUIRE_EQ(to_string(service.links()[0].state), std::string("PAUSED"));

    // Meanwhile B edits the same row, later: the edit of A loses, and the operator brings it back.
    sql(net.app("B"), "UPDATE CUSTOMER SET NAME = 'ultimo' WHERE ID = 1");
    REQUIRE(service.resume_link("A-B"));
    wait_until("the last edit stays", [&] { return same(net, kShopQueries) && table(net.app("A"), "SELECT NAME FROM CUSTOMER WHERE ID = 1") == "ultimo\n"; });
    ConflictRow lost;
    for (const auto& c : service.conflicts(false)) if (c.lost_row.find("pausado") != std::string::npos) lost = c;
    REQUIRE_EQ(lost.node, std::string("A"));
    REQUIRE_EQ(lost.winner, std::string("B"));
    REQUIRE_EQ(lost.key, std::string("1"));
    service.restore_conflict(lost.node, lost.id);
    wait_until("the restored edit is everywhere", [&] { return table(net.app("C"), "SELECT NAME FROM CUSTOMER WHERE ID = 1") == "pausado\n"; });
    REQUIRE(same(net, kShopQueries));

    // A row that B rejects waits there, until the cause disappears.
    sql(net.app("B"), "INSERT INTO BANNED VALUES ('prohibido')");
    sql(net.app("A"), "INSERT INTO CUSTOMER VALUES (3, 'prohibido', NULL, NULL)");
    wait_until("B rejects the row", [&] { return !service.owed().empty(); });
    const auto owed = service.owed();
    REQUIRE_EQ(owed.size(), size_t{1});
    REQUIRE_EQ(owed[0].link + " " + owed[0].table + " " + owed[0].key, std::string("A-B CUSTOMER 3"));
    REQUIRE(owed[0].error.find("NO_X") != std::string::npos);
    wait_until("the status tells it", [&] { return service.links()[0].owed_with_error == 1; });
    sql(net.app("B"), "DELETE FROM BANNED");
    sql(net.app("B"), "UPDATE REPL_OWED SET NEXT_MS = 9999999999999");
    REQUIRE_EQ(service.retry_owed("B", owed[0].link, owed[0].table_number, owed[0].key_hex), 1);
    wait_until("the row arrives", [&] { return service.owed().empty() && same(net, kShopQueries); });

    // The operator asks for the target to be left as the source.
    behind_the_back(net.app("B"), "INVOICE", {"UPDATE INVOICE SET TOTAL = 777 WHERE ID = 101"});
    wait_ms(500);
    REQUIRE(!same(net, kShopQueries));
    service.request_sync("A-B", InitialSync::Replica);
    wait_until("they are equal again", [&] { return same(net, kShopQueries); });

    REQUIRE_EQ(service.purge(), 0); // nothing is that old
    // Another configuration without stopping the program.
    AppConfig other = net.cfg;
    other.links.resize(2);
    service.reload(other);
    REQUIRE(service.is_running());
    sql(net.app("A"), "INSERT INTO CUSTOMER VALUES (4, 'x', NULL, NULL)");
    wait_until("A and B go on", [&] { return number(net.app("B"), "SELECT COUNT(*) FROM CUSTOMER WHERE ID = 4") == 1; });
    REQUIRE_EQ(number(net.app("C"), "SELECT COUNT(*) FROM CUSTOMER WHERE ID = 4"), 0);
    service.reload(net.cfg);
    wait_until("C catches up", [&] { return same(net, kShopQueries); });
    const auto started = std::chrono::steady_clock::now();
    service.stop();
    REQUIRE(std::chrono::steady_clock::now() - started < std::chrono::seconds(10));
    std::cout << "[PASS] the service keeps three nodes equal while they are used, and obeys the operator\n";
}

void test_identity_columns(const Env& env) {
    Net net;
    net.add(env, "A", {});
    net.add(env, "B", {});
    if (net.app("A").engine_major() < 4) {
        std::cout << "[PASS] GENERATED ALWAYS does not exist in this version\n";
        return;
    }
    for (const char* id : {"A", "B"}) {
        sql(net.app(id), std::string("CREATE TABLE TICKET (ID BIGINT GENERATED ALWAYS AS IDENTITY (START WITH ") + (*id == 'A' ? "1" : "2") +
                         " INCREMENT BY 2) PRIMARY KEY, TITLE VARCHAR(20))");
    }
    net.start({link("A", "B"), link("B", "A")});
    REQUIRE(sync_pair(net, "A-B"));
    for (const char* id : {"A", "B"}) for (int i = 0; i < 3; ++i) sql(net.app(id), std::string("INSERT INTO TICKET (TITLE) VALUES ('") + id + "')");
    net.settle();
    sql(net.app("B"), "UPDATE TICKET SET TITLE = 'editado' WHERE ID = 1");
    net.settle();
    net.check_equal({"SELECT * FROM TICKET ORDER BY ID"});
    REQUIRE_EQ(number(net.app("A"), "SELECT COUNT(*) FROM TICKET"), 6);
    std::cout << "[PASS] rows keep the identity that their node gave them\n";
}

// Somebody starts PetrelMesh in both servers, or an old service is still running.
void test_two_processes(const Env& env) {
    struct Times {
        std::chrono::milliseconds a = std::exchange(PairClaim::renew_every, std::chrono::milliseconds(200)), b = std::exchange(PairClaim::trusted_for, std::chrono::milliseconds(1000)),
                                  c = std::exchange(PairClaim::taken_after, std::chrono::milliseconds(3000));
        ~Times() { PairClaim::renew_every = a; PairClaim::trusted_for = b; PairClaim::taken_after = c; }
    } times;
    Net net;
    for (const char* id : {"A", "B"}) net.add(env, id, kShop);
    net.cfg.links = {link("A", "B"), link("B", "A")};
    for (auto& l : net.cfg.links) l.poll_interval_ms = 100;
    for (const auto& n : net.cfg.nodes) prepare_node(net.cfg, n);
    auto all = [](const Coordinator& c, LinkState state) {
        const auto links = c.links();
        return std::all_of(links.begin(), links.end(), [&](const LinkStatus& l) { return l.state == state; });
    };
    auto customers = [&](const char* id) { return number(net.app(id), "SELECT COUNT(*) FROM CUSTOMER"); };

    Coordinator first(net.cfg), second(net.cfg);
    first.start();
    wait_until("the first one works", [&] { return all(first, LinkState::Running); });
    second.start();
    wait_until("the second one sees that it is not needed", [&] { return all(second, LinkState::Elsewhere) && !second.links()[0].note.empty(); });
    REQUIRE(second.links()[0].note.find("(pid ") != std::string::npos);
    sql(net.app("A"), "INSERT INTO CUSTOMER VALUES (1, 'uno', NULL, NULL)");
    wait_until("the first one moves the change", [&] { return customers("B") == 1; });
    wait_ms(4000); // longer than it would take to replace a process that died
    REQUIRE(all(first, LinkState::Running) && all(second, LinkState::Elsewhere));
    for (const auto& n : second.nodes()) REQUIRE(!n.connected);
    REQUIRE_EQ(second.links()[0].applied, uint64_t{0});

    // Stopped in order, the other one takes its place at once.
    first.stop();
    wait_until("the second one takes its place", [&] { return all(second, LinkState::Running); });
    sql(net.app("B"), "INSERT INTO CUSTOMER VALUES (2, 'dos', NULL, NULL)");
    wait_until("the second one moves the change", [&] { return customers("A") == 2; });

    // Another one took it, for example because this computer was suspended: this one stops. That one dies without a word.
    sql(net.app("A"), "UPDATE REPL_CLAIM SET OWNER = 5, WHO = 'otro equipo (pid 1)'");
    const auto taken = std::chrono::steady_clock::now();
    wait_until("the second one stops", [&] { return all(second, LinkState::Elsewhere); });
    REQUIRE(second.links()[0].note.find("otro equipo") != std::string::npos);
    sql(net.app("A"), "INSERT INTO CUSTOMER VALUES (3, 'tres', NULL, NULL)");
    wait_until("the second one works again", [&] { return customers("B") == 3; });
    REQUIRE(std::chrono::steady_clock::now() - taken >= PairClaim::taken_after);
    second.stop();
    REQUIRE_EQ(number(net.app("A"), "SELECT COUNT(*) FROM REPL_CLAIM"), 0);
    REQUIRE(same(net, kShopQueries));
    std::cout << "[PASS] two processes with the same links: only one works, and the other one takes its place\n";
}

void test_events(const Env& env) {
    // Every change is announced, not only the first one: nobody waits for the polling interval.
    Net net;
    for (const char* id : {"A", "B", "C"}) net.add(env, id, kShop);
    net.cfg.links = {link("A", "B"), link("B", "C")};
    for (auto& l : net.cfg.links) l.poll_interval_ms = 60000;
    for (const auto& n : net.cfg.nodes) prepare_node(net.cfg, n);
    Coordinator service(net.cfg);
    service.start();
    wait_until("the nodes are connected", [&] {
        const auto links = service.links();
        const auto nodes = service.nodes(); // each one connects in its own thread
        return std::all_of(links.begin(), links.end(), [](const LinkStatus& l) { return l.state == LinkState::Running; }) &&
               std::all_of(nodes.begin(), nodes.end(), [](const NodeStatus& n) { return n.connected; });
    });
    for (const auto& n : service.nodes()) REQUIRE(n.events);
    for (int i = 1; i <= 5; ++i) {
        wait_ms(100);
        const auto started = std::chrono::steady_clock::now();
        sql(net.app("A"), "INSERT INTO CUSTOMER VALUES (" + std::to_string(i) + ", 'n', 'c', NULL)");
        wait_until("the change reaches the last node", [&] { return number(net.app("C"), "SELECT COUNT(*) FROM CUSTOMER") == i; });
        REQUIRE(std::chrono::steady_clock::now() - started < std::chrono::seconds(5));
    }
    service.stop();
    std::cout << "[PASS] each change is noticed at once\n";
}

void test_same_rows_from_two_links(const Env& env) {
    // In a mesh, two neighbours bring the same new rows at the same time.
    Net net;
    for (const char* id : {"A", "B", "C"}) net.add(env, id, kShop);
    net.start({link("A", "B"), link("A", "C"), link("B", "C")});
    constexpr int kRows = 3000;
    for (int round = 0; round < 4; ++round) {
        const std::string from = std::to_string(round * kRows);
        sql(net.app("A"), "EXECUTE BLOCK AS DECLARE I INTEGER = 0; BEGIN WHILE (I < " + std::to_string(kRows) + ") DO BEGIN"
                          " INSERT INTO CUSTOMER VALUES (" + from + " + :I, 'n', 'c', NULL); I = I + 1; END END");
        net["A"].seal();
        while (net("A-B").cycle.run().worked) {}
        net["B"].seal();
        std::vector<std::thread> both;
        for (const char* id : {"A-C", "B-C"}) {
            both.emplace_back([&net, id] {
                try {
                    while (net(id).cycle.run().worked) {}
                } catch (const std::exception& ex) {
                    std::cerr << "FAILED: " << id << ": " << ex.what() << "\n";
                    std::exit(1);
                }
            });
        }
        for (auto& t : both) t.join();
        REQUIRE_EQ(number(net.app("C"), "SELECT COUNT(*) FROM CUSTOMER"), (round + 1) * kRows);
    }
    net.settle();
    net.check_equal(kShopQueries);
    REQUIRE_EQ(net.conflicts("C"), 0);
    std::cout << "[PASS] two links that bring the same rows at once do not get in each other's way\n";
}

void test_open_applications(const Env& env) {
    Net net;
    net.add(env, "A", kShop);
    net.add(env, "B", kShop);
    net.cfg.links = {link("A", "B")};
    DbSession app; // an application that was there before, with its statements prepared
    app.conn().connect(net["A"].cfg);
    auto insert = [&](DbSession& db, int id) {
        db.begin_write(5);
        db.execute("INSERT INTO CUSTOMER (ID, NAME) VALUES (?, ?)", {id, "x"});
        db.commit();
    };
    insert(app, 1);
    auto r = prepare_node(net.cfg, net["A"].cfg);
    REQUIRE_EQ(r.changed_triggers, 3);
    REQUIRE_EQ(r.open_connections.size(), size_t{2}); // net.app and app
    // This is why they matter. If it ever fails, Firebird has changed and the notice is no longer needed.
    insert(app, 2);
    REQUIRE_EQ(number(net.app("A"), "SELECT COUNT(*) FROM REPL_CAPTURE"), 0);
    app.disconnect();
    app.conn().connect(net["A"].cfg);
    insert(app, 3);
    REQUIRE_EQ(number(net.app("A"), "SELECT COUNT(*) FROM REPL_CAPTURE"), 1);
    // Repeating it does not touch what is already right, so there is nobody to warn.
    r = prepare_node(net.cfg, net["A"].cfg);
    REQUIRE_EQ(r.triggers, 3);
    REQUIRE_EQ(r.changed_triggers, 0);
    REQUIRE(r.open_connections.empty());
    std::cout << "[PASS] the installation tells which applications have to connect again\n";
}

// The operator brings back an edit that lost: every value has to come back as it was.
void test_restore_every_type(const Env& env) {
    Net net;
    net.add(env, "A", {});
    net.add(env, "B", {});
    const bool fb4 = net.app("A").engine_major() >= 4;
    std::string ddl = "CREATE TABLE T (ID INTEGER NOT NULL PRIMARY KEY, N NUMERIC(18,4), F FLOAT, D DOUBLE PRECISION, BO BOOLEAN, DT DATE, TM TIME,"
                      " TS TIMESTAMP, C CHAR(6), V VARCHAR(20), O VARCHAR(20) CHARACTER SET OCTETS, X BLOB SUB_TYPE TEXT, Y BLOB SUB_TYPE BINARY, E DATE";
    if (fb4) ddl += ", I128 INT128, N38 NUMERIC(38,6), D16 DECFLOAT(16), D34 DECFLOAT(34), TMZ TIME WITH TIME ZONE, TSZ TIMESTAMP WITH TIME ZONE";
    for (const char* id : {"A", "B"}) sql(net.app(id), ddl + ")");
    net.start({link("A", "B"), link("B", "A")});
    auto& a = net.app("A");
    sql(a, "INSERT INTO T (ID) VALUES (1)");
    net.settle();
    sql(a, "UPDATE T SET N = -99999999999999.9999, F = 0.1, D = 1e0 / 3e0, BO = TRUE, DT = DATE '2024-02-29', TM = TIME '23:59:59.9999',"
           " TS = TIMESTAMP '1999-12-31 23:59:59.9999', C = 'ñ', V = 'a  ', O = x'00FF20', X = 'línea', Y = x'0001FF'" +
           std::string(fb4 ? ", I128 = CAST('-170141183460469231731687303715884105728' AS INT128), N38 = -12345678901234567890123456789012.654321,"
                             " D16 = CAST('Infinity' AS DECFLOAT(16)), D34 = CAST('1.234567890123456789012345678901234E-6143' AS DECFLOAT(34)),"
                             " TMZ = TIME '10:11:12.1314 -03:00', TSZ = TIMESTAMP '2024-02-29 23:59:59.9999 America/Argentina/Buenos_Aires'" : ""));
    std::string query = "SELECT N, D - 1e0 / 3e0, F - CAST(0.1 AS FLOAT), BO, DT, TM, TS, C || '.', V || '.', OCTET_LENGTH(O), HASH(O), X, HASH(Y), E";
    if (fb4) for (const char* c : {"I128", "N38", "D16", "D34", "TMZ", "TSZ"}) query += std::string(", CAST(") + c + " AS VARCHAR(90))";
    query += " FROM T";
    const std::string expected = table(a, query);
    wait_ms(20);
    sql(net.app("B"), "UPDATE T SET E = DATE '2000-01-01'");
    net.settle();
    REQUIRE_EQ(net.conflicts("A"), 1);
    REQUIRE(table(a, query) != expected);
    restore_conflict(net.cfg, net["A"].cfg, number(a, "SELECT ID FROM REPL_CONFLICT"));
    REQUIRE_EQ(table(a, query), expected);
    net.settle();
    REQUIRE_EQ(table(net.app("B"), query), expected);
    REQUIRE_EQ(table(a, "SELECT STATUS FROM REPL_CONFLICT"), std::string("R\n"));
    std::cout << "[PASS] an edit that lost can be brought back whatever its types\n";
}

// B only receives from A and passes it on to C. An edit made in B is undone, and C must not keep it.
void test_one_way_chain(const Env& env) {
    Net net;
    for (const char* id : {"A", "B", "C"}) net.add(env, id, kShop);
    net.start({link("A", "B", ConflictPolicy::OneWay), link("B", "C"), link("C", "B")});
    sql(net.app("A"), "INSERT INTO CUSTOMER VALUES (1, 'Ana', NULL, NULL)");
    net.settle();
    for (int i = 0; i < 2; ++i) {
        wait_ms(20);
        sql(net.app("B"), "UPDATE CUSTOMER SET NAME = 'editado en B' WHERE ID = 1");
        net["B"].seal();
        net("B-C").cycle.run(); // C gets it before it is undone
        REQUIRE_EQ(table(net.app("C"), "SELECT NAME FROM CUSTOMER"), std::string("editado en B\n"));
        net.settle();
        for (const char* id : {"A", "B", "C"}) REQUIRE_EQ(table(net.app(id), "SELECT NAME FROM CUSTOMER"), std::string("Ana\n"));
    }
    // What A writes afterwards still goes all the way.
    wait_ms(20);
    sql(net.app("A"), "UPDATE CUSTOMER SET NAME = 'Ana Maria' WHERE ID = 1");
    net.settle();
    for (const char* id : {"A", "B", "C"}) REQUIRE_EQ(table(net.app(id), "SELECT NAME FROM CUSTOMER"), std::string("Ana Maria\n"));
    std::cout << "[PASS] one_way: an edit that is undone is undone further on too\n";
}

// The source cannot even write the key of a row that was added in the target: the others must go on.
void test_one_way_odd_key(const Env& env) {
    Net net;
    net.add(env, "A", {"CREATE TABLE K (C VARCHAR(10) CHARACTER SET WIN1252 NOT NULL PRIMARY KEY, V INTEGER)"});
    net.add(env, "B", {"CREATE TABLE K (C VARCHAR(10) CHARACTER SET UTF8 NOT NULL PRIMARY KEY, V INTEGER)"});
    net.start({link("A", "B", ConflictPolicy::OneWay)});
    sql(net.app("A"), "INSERT INTO K VALUES ('ñ', 1)");
    net.settle();
    sql(net.app("B"), "INSERT INTO K VALUES ('日本', 1)");
    sql(net.app("B"), "UPDATE K SET V = 5 WHERE C = 'ñ'");
    sql(net.app("A"), "INSERT INTO K VALUES ('b', 2)");
    net.settle();
    REQUIRE_EQ(table(net.app("B"), "SELECT C, V FROM K WHERE V > 1 OR C = 'ñ' ORDER BY V"), std::string("ñ|1\nb|2\n"));
    std::cout << "[PASS] one_way: a key that the source cannot write does not stop the link\n";
}

// A key that both nodes write with other capitals or accents is one row.
void test_accents_when_comparing(const Env& env) {
    for (const std::string both : {"CREATE TABLE U (C VARCHAR(20) CHARACTER SET UTF8 NOT NULL PRIMARY KEY COLLATE UNICODE_CI_AI, V INTEGER)",
                                   "CREATE TABLE U (C VARCHAR(20) CHARACTER SET UTF8 NOT NULL PRIMARY KEY COLLATE UNICODE_CI, V INTEGER)"}) {
        Net net;
        net.add(env, "A", {both});
        net.add(env, "B", {both});
        const bool accents = both.find("_AI") != std::string::npos;
        sql(net.app("A"), std::string("INSERT INTO U VALUES ('") + (accents ? "Camión" : "Camion") + "', 1)");
        sql(net.app("B"), "INSERT INTO U VALUES ('CAMION', 1)");
        for (const char* id : {"A", "B"}) sql(net.app(id), "INSERT INTO U VALUES ('igual', 1)");
        net.start({link("A", "B"), link("B", "A")});
        for (const auto place : {DigestPlace::Client, DigestPlace::Servers}) {
            CompareOptions opt;
            opt.recheck_rounds = 2;
            opt.recheck_wait_ms = 10;
            opt.digests = place;
            const auto r = NodeComparer::run(net.app("A"), net.app("B"), link("A", "B"), opt);
            REQUIRE_EQ(r.at(0).diffs.size(), size_t{1});
            REQUIRE(r[0].diffs[0].kind == DiffKind::Different);
        }
        PairSync::Report rep;
        REQUIRE(!sync_pair(net, "A-B", &rep));
        REQUIRE_EQ(rep.undecided, 1);
        request_sync(net.cfg, "A-B", InitialSync::Merge);
        REQUIRE(sync_pair(net, "A-B"));
        net.settle();
        net.check_equal({"SELECT C, V FROM U ORDER BY C"});
        REQUIRE_EQ(number(net.app("B"), std::string("SELECT COUNT(*) FROM U WHERE CAST(C AS VARCHAR(20) CHARACTER SET OCTETS) = CAST('") +
                          (accents ? "Camión" : "Camion") + "' AS VARCHAR(20) CHARACTER SET OCTETS)"), 1);
    }
    std::cout << "[PASS] keys written with other capitals or accents are compared as one row\n";
}

// "ask" leaves everything as it was, also what only one of the nodes may write.
void test_ask_touches_nothing(const Env& env) {
    {
        Net net;
        for (const char* id : {"A", "B"}) {
            net.add(env, id, kShop);
            sql(net.app(id), std::string("INSERT INTO CUSTOMER VALUES (1, 'de ") + id + "', NULL, NULL)");
        }
        sql(net.app("B"), "INSERT INTO CUSTOMER VALUES (2, 'solo B', NULL, NULL)");
        net.start({link("A", "B", ConflictPolicy::OneWay)});
        PairSync::Report r;
        REQUIRE(!sync_pair(net, "A-B", &r));
        REQUIRE_EQ(r.undecided, 2);
        REQUIRE_EQ(table(net.app("B"), "SELECT ID, NAME FROM CUSTOMER ORDER BY ID"), std::string("1|de B\n2|solo B\n"));
        request_sync(net.cfg, "A-B", InitialSync::Replica);
        REQUIRE(sync_pair(net, "A-B"));
        REQUIRE_EQ(table(net.app("B"), "SELECT ID, NAME FROM CUSTOMER ORDER BY ID"), std::string("1|de A\n"));
    }
    {
        Net net;
        for (const char* id : {"A", "B"}) net.add(env, id, kShop);
        net.start({link("A", "B"), link("B", "A")});
        sql(net.app("A"), "INSERT INTO CUSTOMER VALUES (1, 'x', NULL, NULL)");
        REQUIRE(sync_pair(net, "A-B"));
        net.settle();
        behind_the_back(net.app("B"), "CUSTOMER", {"UPDATE CUSTOMER SET NAME = 'a escondidas'"});
        sql(net.app("A"), "UPDATE REPL_ACK SET AGAIN = 1"); // another look, and the versions are the same
        PairSync::Report r;
        REQUIRE(!sync_pair(net, "A-B", &r));
        REQUIRE_EQ(r.undecided, 1);
        REQUIRE_EQ(table(net.app("B"), "SELECT NAME FROM CUSTOMER"), std::string("a escondidas\n"));
        REQUIRE_EQ(table(net.app("A"), "SELECT NAME FROM CUSTOMER"), std::string("x\n"));
    }
    std::cout << "[PASS] nothing changes until the operator answers\n";
}

// A batch without any row to number does not use a number up.
void test_busy_numbering(const Env& env) {
    Net net;
    net.add(env, "A", kShop);
    net.add(env, "B", kShop);
    net.start({link("A", "B"), link("B", "A")});
    auto& a = net.app("A");
    sql(a, "INSERT INTO CUSTOMER VALUES (1, 'x', NULL, NULL)");
    net.settle();
    sql(a, "UPDATE CUSTOMER SET NAME = 'y'");
    const int64_t before = number(a, "SELECT SEAL FROM REPL_NODE");
    FbConnection other;
    other.connect(net["A"].cfg);
    auto tx = other.start_transaction(false);
    other.execute_in_tx(*tx, "UPDATE REPL_VERSION SET VER = VER");
    for (int i = 0; i < 3; ++i) {
        const auto r = net["A"].seal();
        REQUIRE(r.skipped > 0 && r.keys == 0);
        REQUIRE_EQ(r.seal, 0);
    }
    REQUIRE_EQ(number(a, "SELECT SEAL FROM REPL_NODE"), before);
    tx->rollback();
    REQUIRE_EQ(net["A"].seal().keys, 1);
    net.settle();
    net.check_equal(kShopQueries);

    // While a link is disabled its changes are numbered all the same: they do not pile up, one row per edit.
    for (auto& l : net.cfg.links) l.enabled = false;
    Coordinator service(net.cfg);
    service.start();
    for (int i = 0; i < 5; ++i) sql(a, "UPDATE CUSTOMER SET NAME = 'z" + std::to_string(i) + "'");
    wait_until("the edits are numbered", [&] { return number(a, "SELECT COUNT(*) FROM REPL_CAPTURE") == 0; });
    service.stop();
    REQUIRE_EQ(table(net.app("B"), "SELECT NAME FROM CUSTOMER"), std::string("y\n"));
    std::cout << "[PASS] numbering while rows are in use, and while links are disabled\n";
}

// 40 days pass for a node.
void grow_old(FbConnection& c) {
    const std::string back = std::to_string(40LL * 24 * 3600 * 1000);
    sql(c, "UPDATE REPL_VERSION SET VER = VER - " + back + " * 65536");
    sql(c, "UPDATE REPL_SEAL SET AT_MS = AT_MS - " + back);
}
const NodePurge::Connect kConnect = [](const NodeConfig& n, DbSession& s) { s.conn().connect(n); };

// A backup may bring back more edits without a version than a batch takes. All of them are older than the restoration.
// What a link starts to carry later: rows that were there before the triggers, and edits that travelled without a column.
void test_scope_that_grows(const Env& env) {
    Net net;
    for (const char* id : {"A", "B"}) net.add(env, id, {"CREATE TABLE X (ID INTEGER NOT NULL PRIMARY KEY, V INTEGER)",
                                                        "CREATE TABLE Y (ID INTEGER NOT NULL PRIMARY KEY, V INTEGER)"});
    sql(net.app("A"), "INSERT INTO Y VALUES (1, 7)");
    LinkConfig ab = link("A", "B"), ba = link("B", "A");
    ab.exclude_tables = ba.exclude_tables = {"Y"};
    net.start({ab, ba});
    REQUIRE(sync_pair(net, "A-B"));
    sql(net.app("A"), "INSERT INTO X VALUES (1, 1)");
    sql(net.app("B"), "INSERT INTO X VALUES (2, 2)");
    net.settle();
    REQUIRE_EQ(number(net.app("B"), "SELECT COUNT(*) FROM Y"), 0);

    const auto widen = [&](bool with_y) {
        net.links.clear();
        LinkConfig x = link("A", "B"), y = link("B", "A");
        if (!with_y) x.exclude_tables = y.exclude_tables = {"Y"};
        net.start({x, y});
    };
    widen(true);
    REQUIRE(sync_pair(net, "A-B"));
    net.settle();
    REQUIRE_EQ(number(net.app("B"), "SELECT COUNT(*) FROM Y"), 1);
    const int64_t times = number(net.app("B"), "SELECT SYNC_NO FROM REPL_CURSOR");
    REQUIRE(sync_pair(net, "A-B"));
    REQUIRE_EQ(number(net.app("B"), "SELECT SYNC_NO FROM REPL_CURSOR"), times); // once is enough

    // Out for a while, with an edit in the meantime, and back.
    widen(false);
    REQUIRE(sync_pair(net, "A-B"));
    sql(net.app("A"), "UPDATE Y SET V = 8");
    net.settle();
    widen(true);
    PairSync::Report asked;
    REQUIRE(!sync_pair(net, "A-B", &asked)); // nobody noted that edit: only the operator knows
    REQUIRE_EQ(asked.undecided, 1);
    request_sync(net.cfg, "A-B", InitialSync::Merge);
    REQUIRE(sync_pair(net, "A-B"));
    net.settle();
    REQUIRE_EQ(number(net.app("B"), "SELECT V FROM Y"), 8);

    // A new column, used before the links know about it. Each row is complete in the node where it was edited.
    for (auto& l : net.links) {
        l->src.release_statements();
        l->dst.release_statements();
    }
    net.links.clear();
    for (const char* id : {"A", "B"}) net[id].own.disconnect();
    sql(net.app("B"), "ALTER TABLE X ADD NUEVA INTEGER");
    net.start({link("A", "B"), link("B", "A")});
    sql(net.app("B"), "UPDATE X SET NUEVA = 20 WHERE ID = 2");
    net.settle();
    net.links.clear();
    for (const char* id : {"A", "B"}) net[id].own.disconnect();
    sql(net.app("A"), "ALTER TABLE X ADD NUEVA INTEGER");
    net.start({link("A", "B"), link("B", "A")});
    PairSync::Report r;
    REQUIRE(sync_pair(net, "A-B", &r));
    REQUIRE_EQ(r.undecided, 0);
    net.settle();
    net.check_equal({"SELECT ID, V, NUEVA FROM X ORDER BY ID", "SELECT * FROM Y"});
    REQUIRE_EQ(number(net.app("A"), "SELECT NUEVA FROM X WHERE ID = 2"), 20);
    std::cout << "[PASS] tables and columns that a link starts to carry later\n";
}

// A permission that is missing in one table stops only that table, and nothing has to be restarted after granting it.
void test_missing_permission(const Env& env) {
    Net net;
    for (const char* id : {"A", "B"}) net.add(env, id, {"CREATE TABLE X (ID INTEGER NOT NULL PRIMARY KEY, V INTEGER)",
                                                        "CREATE TABLE Y (ID INTEGER NOT NULL PRIMARY KEY, V INTEGER)"});
    net.start({});
    const std::string user = "PM_R" + env.tag.substr(0, 24);
    struct Cleanup {
        FbConnection& c;
        std::string name;
        ~Cleanup() { try { sql(c, "DROP USER " + name); } catch (...) {} }
    } cleanup{net.app("A"), user};
    for (const char* id : {"A", "B"}) {
        ControlSchema::ensure_replication_user(net.app(id), user, "PrmPass6!");
        sql(net.app(id), "GRANT ALL ON X TO USER " + user);
    }
    sql(net.app("A"), "GRANT ALL ON Y TO USER " + user);
    sql(net.app("B"), "GRANT SELECT, INSERT, REFERENCES ON Y TO USER " + user);
    net.cfg.links = {link("A", "B"), link("B", "A")};
    for (auto& [id, n] : net.nodes) {
        n->install(net.cfg);
        n->cfg.user = user;
        n->cfg.password = "PrmPass6!";
    }
    for (const auto& l : net.cfg.links) net.links.push_back(std::make_unique<Link>(net.cfg, l, net[l.source], net[l.target]));
    sql(net.app("A"), "INSERT INTO X VALUES (1, 1)");
    sql(net.app("A"), "INSERT INTO Y VALUES (1, 1)");
    net.settle();
    REQUIRE_EQ(number(net.app("B"), "SELECT COUNT(*) FROM X"), 1);
    REQUIRE_EQ(number(net.app("B"), "SELECT COUNT(*) FROM Y"), 0);
    REQUIRE_EQ(number(net.app("B"), "SELECT COUNT(*) FROM REPL_OWED WHERE ERROR_CODE IS NOT NULL"), 1);
    sql(net.app("B"), "GRANT ALL ON Y TO USER " + user);
    net.links.clear(); // a connection that was open does not notice
    for (const auto& l : net.cfg.links) net.links.push_back(std::make_unique<Link>(net.cfg, l, net[l.source], net[l.target]));
    net("A-B").cycle.retry_denied();
    net.settle();
    REQUIRE_EQ(number(net.app("B"), "SELECT COUNT(*) FROM Y"), 1);
    // The same in the node that is read.
    sql(net.app("A"), "REVOKE ALL ON Y FROM USER " + user);
    net.links.clear();
    for (const auto& l : net.cfg.links) net.links.push_back(std::make_unique<Link>(net.cfg, l, net[l.source], net[l.target]));
    sql(net.app("A"), "UPDATE Y SET V = 2");
    sql(net.app("A"), "UPDATE X SET V = 2");
    net.settle();
    REQUIRE_EQ(number(net.app("B"), "SELECT V FROM X"), 2);
    REQUIRE_EQ(number(net.app("B"), "SELECT V FROM Y"), 1);
    REQUIRE_EQ(number(net.app("B"), "SELECT COUNT(*) FROM REPL_OWED"), 1);
    std::cout << "[PASS] a missing permission stops only its table\n";
}

// Rows owed by tables that do not travel any more do not take the place of the others.
void test_owed_of_retired_tables(const Env& env) {
    Net net;
    for (const char* id : {"A", "B"}) net.add(env, id, {"CREATE TABLE X (ID INTEGER NOT NULL PRIMARY KEY, V INTEGER)"});
    net.start({link("A", "B")});
    REQUIRE(sync_pair(net, "A-B"));
    sql(net.app("A"), "INSERT INTO X VALUES (1, 1)");
    net.settle();
    sql(net.app("B"), "EXECUTE BLOCK AS DECLARE I INTEGER = 0; BEGIN WHILE (I < 501) DO BEGIN"
                      " INSERT INTO REPL_OWED (L, T, K, TABLE_NAME, OWN_T, ATTEMPTS, NEXT_MS, SINCE_MS) SELECT L, 999, :I, 'VIEJA', 999, 1, 0, 0 FROM REPL_CURSOR;"
                      " I = I + 1; END"
                      " INSERT INTO REPL_OWED (L, T, K, TABLE_NAME, OWN_T, ATTEMPTS, NEXT_MS, SINCE_MS)"
                      " SELECT C.L, V.T, V.K, 'X', V.T, 1, 1, 0 FROM REPL_CURSOR C CROSS JOIN REPL_VERSION V; END");
    net.settle();
    REQUIRE_EQ(number(net.app("B"), "SELECT COUNT(*) FROM REPL_OWED WHERE T <> 999"), 0);
    std::cout << "[PASS] rows owed by retired tables do not stop the others\n";
}

void test_restored_pending_edits(const Env& env) {
    Net net;
    net.add(env, "A", kShop);
    net.add(env, "B", kShop);
    net.start({link("A", "B"), link("B", "A")});
    // The last one that is numbered, by its key.
    sql(net.app("A"), "INSERT INTO CUSTOMER VALUES (99999999, 'borrada en A', NULL, NULL)");
    REQUIRE(sync_pair(net, "A-B"));
    net.settle();
    grow_old(net.app("A"));
    grow_old(net.app("B"));
    Backup backup(net, "B");
    sql(net.app("A"), "DELETE FROM CUSTOMER");
    net.settle();
    grow_old(net.app("A"));
    NodePurge purge(net.cfg, "A", kConnect);
    REQUIRE(purge.run(net["A"].own).versions >= 1);

    backup.restore();
    sql(net.app("B"), "EXECUTE BLOCK AS DECLARE I INTEGER = 1; BEGIN WHILE (I <= 20500) DO BEGIN INSERT INTO CUSTOMER (ID) VALUES (:I); I = I + 1; END"
                      " UPDATE CUSTOMER SET NAME = 'vieja' WHERE ID = 99999999; END");
    sql(net.app("B"), "UPDATE REPL_CAPTURE SET TS = TS - " + std::to_string(80LL * 24 * 3600 * 1000));
    REQUIRE(sync_pair(net, "A-B"));
    REQUIRE_EQ(number(net.app("B"), "SELECT COUNT(*) FROM REPL_CAPTURE"), 0);
    net.settle();
    for (const char* id : {"A", "B"}) REQUIRE_EQ(number(net.app(id), "SELECT COUNT(*) FROM CUSTOMER WHERE ID = 99999999"), 0);
    std::cout << "[PASS] the edits that a backup brings back are all numbered before comparing\n";
}

void test_purge_neighbours(const Env& env) {
    {
        // B was never there: it is waited for, but not forever, and it still has to be asked about when it arrives.
        Net net;
        net.add(env, "A", kShop);
        net.add(env, "B", kShop);
        for (const char* id : {"A", "B"}) {
            sql(net.app(id), "INSERT INTO CUSTOMER VALUES (1, 'x', NULL, NULL)");
            sql(net.app(id), "INSERT INTO CUSTOMER VALUES (2, 'x', NULL, NULL)");
        }
        net.start({link("A", "B"), link("B", "A")});
        sql(net.app("A"), "DELETE FROM CUSTOMER WHERE ID = 1");
        net["A"].seal();
        grow_old(net.app("A"));
        NodePurge purge(net.cfg, "A", kConnect);
        REQUIRE_EQ(purge.run(net["A"].own).waiting_for, std::string("B"));
        sql(net.app("A"), "UPDATE REPL_ACK SET AT_MS = 0");
        REQUIRE_EQ(purge.run(net["A"].own).versions, 1);
        PairSync::Report r;
        REQUIRE(!sync_pair(net, "A-B", &r)); // not taken for a node that was restored
        REQUIRE_EQ(r.undecided, 1);
    }
    {
        // B was restored and nobody noticed yet: what it confirmed is not true any more.
        Net net;
        net.add(env, "A", kShop);
        net.add(env, "B", kShop);
        net.start({link("A", "B"), link("B", "A")});
        sql(net.app("A"), "INSERT INTO CUSTOMER VALUES (1, 'x', NULL, NULL)");
        REQUIRE(sync_pair(net, "A-B"));
        net.settle();
        Backup backup(net, "B");
        sql(net.app("A"), "DELETE FROM CUSTOMER");
        net.settle();
        backup.restore();
        grow_old(net.app("A"));
        NodePurge purge(net.cfg, "A", kConnect);
        const auto r = purge.run(net["A"].own);
        REQUIRE_EQ(r.versions, 0);
        REQUIRE_EQ(r.waiting_for, std::string("B"));
        REQUIRE(sync_pair(net, "A-B"));
        net.settle();
        net.check_equal(kShopQueries);
    }
    {
        // A sends to B and does not exist any more. It is not waited for either; if it comes back, both are reconciled.
        Net net;
        net.add(env, "A", kShop);
        net.add(env, "B", kShop);
        net.start({link("A", "B", ConflictPolicy::OneWay)});
        sql(net.app("A"), "INSERT INTO CUSTOMER VALUES (1, 'x', NULL, NULL)");
        REQUIRE(sync_pair(net, "A-B"));
        net.settle();
        sql(net.app("A"), "DELETE FROM CUSTOMER");
        net.settle();
        grow_old(net.app("B"));
        NodePurge purge(net.cfg, "B", [](const NodeConfig&, DbSession&) { throw std::runtime_error("apagado"); });
        REQUIRE_EQ(purge.run(net["B"].own).waiting_for, std::string("A"));
        sql(net.app("B"), "UPDATE REPL_CURSOR SET AT_MS = 0");
        for (int i = 0; i < 2; ++i) REQUIRE_EQ(purge.run(net["B"].own).versions, 1 - i);
        REQUIRE_EQ(table(net.app("B"), "SELECT STATE FROM REPL_CURSOR"), std::string("S\n"));
        REQUIRE(sync_pair(net, "A-B"));
        REQUIRE_EQ(table(net.app("B"), "SELECT STATE FROM REPL_CURSOR"), std::string("A\n"));
    }
    {
        // A row that waits because the source was editing it tells which row of this node it is.
        Net net;
        net.add(env, "A", kShop);
        net.add(env, "B", kShop);
        net.start({link("A", "B"), link("B", "A")});
        sql(net.app("A"), "INSERT INTO CUSTOMER VALUES (1, 'x', NULL, NULL)");
        net["A"].seal();
        sql(net.app("A"), "UPDATE CUSTOMER SET NAME = 'y'");
        net("A-B").cycle.run();
        REQUIRE_EQ(table(net.app("B"), "SELECT OWN_K FROM REPL_OWED"), std::string("1\n"));
    }
    std::cout << "[PASS] the purge does not wait forever, and does not trust a node that was restored\n";
}

} // namespace

int main(int argc, char** argv) {
    return run_tests(argc, argv, {
        {"both_ways", test_both_ways},
        {"every_type", test_every_type},
        {"conflicts", test_conflicts},
        {"three_nodes", test_three_nodes},
        {"foreign_keys", test_foreign_keys},
        {"unique_values", test_unique_values},
        {"busy_rows", test_busy_rows},
        {"effects_of_triggers", test_effects_of_triggers},
        {"one_way", test_one_way},
        {"mapping_and_charsets", test_mapping_and_charsets},
        {"difficult_keys", test_difficult_keys},
        {"accents_in_keys", test_accents_in_keys},
        {"initial_sync", test_initial_sync},
        {"big_tree", test_big_tree},
        {"initial_sync_of_a_line", test_initial_sync_of_a_line},
        {"initial_differences", test_initial_differences},
        {"restored_backup", test_restored_backup},
        {"restored_target_of_one_link", test_restored_target_of_one_link},
        {"purge", test_purge},
        {"service", test_service},
        {"events", test_events},
        {"two_processes", test_two_processes},
        {"same_rows_from_two_links", test_same_rows_from_two_links},
        {"open_applications", test_open_applications},
        {"identity_columns", test_identity_columns},
        {"restore_every_type", test_restore_every_type},
        {"one_way_chain", test_one_way_chain},
        {"one_way_odd_key", test_one_way_odd_key},
        {"accents_when_comparing", test_accents_when_comparing},
        {"ask_touches_nothing", test_ask_touches_nothing},
        {"busy_numbering", test_busy_numbering},
        {"restored_pending_edits", test_restored_pending_edits},
        {"scope_that_grows", test_scope_that_grows},
        {"missing_permission", test_missing_permission},
        {"owed_of_retired_tables", test_owed_of_retired_tables},
        {"purge_neighbours", test_purge_neighbours},
    });
}
