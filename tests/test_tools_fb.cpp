// What surrounds the replication engine, against real Firebird databases: comparing nodes, checking permissions, the
// application's own triggers, and the web server. See fb_test_env.hpp for the settings.

#include "core/config.hpp"
#include "core/json.hpp"
#include "core/logger.hpp"
#include "engine/compare.hpp"
#include "engine/coordinator.hpp"
#include "engine/node_admin.hpp"
#include "fb/fb_metadata.hpp"
#include "fb_test_env.hpp"
#include "schema/capture.hpp"
#include "schema/control_schema.hpp"
#include "schema/permissions.hpp"
#include "schema/schema_audit.hpp"
#include "web/http_server.hpp"

#include <functional>
#include <map>
#include <memory>
#include <thread>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

using namespace petrelmesh;
using namespace petrelmesh::test;

namespace {

using V = std::vector<std::string>;

LinkConfig link(const std::string& from, const std::string& to) {
    LinkConfig l;
    l.id = from + "-" + to;
    l.source = from;
    l.target = to;
    l.poll_interval_ms = 200;
    return l;
}

// A database that is deleted at the end.
struct Database {
    NodeConfig node;
    FbConnection conn;

    Database(const Env& env, const std::string& id, const std::string& charset = "UTF8") : node(env.node(id, charset)) {
        conn.create_database(node.database, node.user, node.password, charset);
        conn.disconnect();
        conn.connect(node);
    }
    ~Database() {
        try {
            if (!conn.is_connected()) conn.connect(node);
            conn.drop_database();
        } catch (const std::exception& ex) {
            std::cerr << "drop " << node.id << ": " << ex.what() << "\n";
        }
    }
};

std::string diff_text(const TableCompareResult& t) {
    std::string out;
    for (const auto& d : t.diffs) {
        out += d.kind == DiffKind::OnlySource ? "[-" : d.kind == DiffKind::OnlyTarget ? "[+" : "[~";
        out += d.key;
        for (const auto& c : d.columns) out += " " + c;
        out += d.moving ? " moving]" : "]";
    }
    return out;
}

void test_compare(const Env& env) {
    Database da(env, "A"), db(env, "B");
    FbConnection &a = da.conn, &b = db.conn;
    const bool fb4 = a.engine_major() >= 4;
    auto insert_rows = [](int from, int to) {
        return "EXECUTE BLOCK AS DECLARE I INTEGER = " + std::to_string(from) + "; BEGIN WHILE (I < " + std::to_string(to) + ") DO BEGIN"
            " INSERT INTO T (A, B, C, N, D, F, S, H, W, DT, TM, TS, BO, X, Y, O) VALUES (:I / 100, (:I - :I / 100 * 100), 'k|' || (:I - :I / 7 * 7), :I / 100.0,"
            " :I / 7e0, :I / 3e0, 'v' || :I, 'h' || (:I - :I / 9 * 9), 'w' || :I, DATE '2020-01-01' + (:I - :I / 900 * 900), TIME '10:11:12.1314',"
            " DATEADD(:I MINUTE TO TIMESTAMP '2020-01-01 00:00:00'), (:I - :I / 2 * 2) = 0,"
            " IIF(:I < 200, 'texto ' || :I, NULL), IIF(:I < 200, 'bin ' || :I, NULL), x'0001FF20');"
            " I = I + 1; END END";
    };
    for (FbConnection* c : {&a, &b}) {
        sql(*c, "CREATE TABLE T (A INTEGER NOT NULL, B SMALLINT NOT NULL, C VARCHAR(20) NOT NULL, N NUMERIC(15,2), D DOUBLE PRECISION,"
                " F FLOAT, S VARCHAR(40), H CHAR(10), W VARCHAR(4000), DT DATE, TM TIME, TS TIMESTAMP, BO BOOLEAN, X BLOB SUB_TYPE TEXT,"
                " Y BLOB SUB_TYPE BINARY, O CHAR(4) CHARACTER SET OCTETS, CALC COMPUTED BY (A * 2), PRIMARY KEY (A, B, C))");
        sql(*c, "CREATE TABLE NOPK (A INTEGER)");
        // As in databases that come from Firebird 1.x or 2.x: these hide the built-in functions.
        for (const char* f : {"MOD", "BIN_AND", "ASCII_CHAR"}) {
            sql(*c, std::string("DECLARE EXTERNAL FUNCTION ") + f + " INTEGER, INTEGER RETURNS INTEGER BY VALUE"
                    " ENTRY_POINT 'IB_UDF_none' MODULE_NAME 'ib_udf'");
        }
        sql(*c, "CREATE TABLE U (ID CHAR(16) CHARACTER SET OCTETS NOT NULL PRIMARY KEY, V INTEGER)");
        sql(*c, "INSERT INTO U VALUES (x'000102030405060708090A0B0C0D0E20', 1)");
        sql(*c, insert_rows(0, 3000));
    }
    sql(a, "CREATE TABLE ONLY_A (ID INTEGER NOT NULL PRIMARY KEY)");

    LinkConfig l = link("A", "B");
    CompareOptions opt;
    opt.recheck_wait_ms = 10;
    // Runs both ways of computing digests; they must agree.
    auto compare = [&](const std::string& name) {
        std::string first;
        uint64_t rows = 0;
        for (bool client : {false, true}) {
            opt.digests = client ? DigestPlace::Client : DigestPlace::Servers;
            opt.table = name;
            const auto r = NodeComparer::run(a, b, l, opt);
            REQUIRE(r.size() == 1 && r[0].skipped.empty());
            REQUIRE(r[0].server_side == (fb4 && !client));
            if (client) REQUIRE(diff_text(r[0]) == first && r[0].source_rows == rows);
            first = diff_text(r[0]);
            rows = r[0].source_rows;
        }
        return first;
    };
    REQUIRE_EQ(compare("T"), "");
    REQUIRE_EQ(compare("U"), "");

    // A table that cannot be compared is reported, never passed over.
    opt.table.clear();
    opt.digests = DigestPlace::Auto;
    std::map<std::string, std::string> skipped;
    for (const auto& t : NodeComparer::run(a, b, l, opt)) skipped[t.source_table] = t.skipped;
    REQUIRE(skipped.size() == 4 && skipped["T"].empty() && !skipped["NOPK"].empty() && !skipped["ONLY_A"].empty());

    // Every type, one change at a time. Row 5 is A=0, B=5, C=k|5.
    const std::string row5 = " WHERE A = 0 AND B = 5";
    const std::vector<std::pair<std::string, std::string>> changes = {
        {"N", "0.06"},      {"D", "D + 1.2e-16"},          {"F", "1.6666668e0"},      {"S", "S || ' '"},
        {"S", "''"},        {"S", "NULL"},                 {"H", "'h6'"},             {"W", "W || 'x'"},
        {"DT", "DT + 1"},   {"TM", "TIME '10:11:12.1315'"}, {"TS", "TS + 0.0000116"}, {"BO", "NOT BO"},
        {"X", "X || '.'"},  {"X", "NULL"},                 {"Y", "Y || '.'"},         {"O", "x'0001FF00'"}};
    for (const auto& [col, expr] : changes) {
        sql(b, "UPDATE T SET " + col + " = " + expr + row5);
        REQUIRE_EQ(compare("T"), "[~A=0, B=5, C=k|5 " + col + "]");
        sql(b, "DELETE FROM T" + row5);
        REQUIRE_EQ(compare("T"), "[-A=0, B=5, C=k|5]");
        sql(b, insert_rows(5, 6));
        REQUIRE_EQ(compare("T"), "");
    }

    // Two rows that swap a value: sums of digests must not cancel out.
    const std::string swap = "UPDATE T SET S = CASE S WHEN 'v10' THEN 'v11' ELSE 'v10' END WHERE S IN ('v10', 'v11')";
    sql(b, swap);
    REQUIRE_EQ(compare("T"), "[~A=0, B=10, C=k|3 S][~A=0, B=11, C=k|4 S]");
    sql(b, swap);

    sql(b, "INSERT INTO T (A, B, C) VALUES (900, 1, 'extra')");
    sql(b, "DELETE FROM U");
    REQUIRE_EQ(compare("T"), "[+A=900, B=1, C=extra]");
    REQUIRE_EQ(compare("U"), "[-ID=x'000102030405060708090A0B0C0D0E20']");

    // The limit stops the search and says so.
    sql(b, "UPDATE T SET N = N + 1 WHERE A < 5");
    opt.max_diffs = 50;
    opt.table = "T";
    auto cut = NodeComparer::run(a, b, l, opt);
    REQUIRE(cut[0].truncated && cut[0].diffs.size() == 50 && cut[0].source_rows == 3000 && cut[0].target_rows == 3001);
    opt.max_diffs = 1000;
    cut = NodeComparer::run(a, b, l, opt);
    REQUIRE(!cut[0].truncated && cut[0].diffs.size() == 501);
    sql(b, "UPDATE T SET N = N - 1 WHERE A < 5");

    // A row that arrives while comparing is not a difference.
    opt.recheck_wait_ms = 5000; // far more than the delete below needs, even on a slow disk
    FbConnection c; // connected beforehand: connecting over TCP can take longer than the wait
    c.connect(db.node);
    std::thread late([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        sql(c, "DELETE FROM T WHERE A = 900");
    });
    const auto transit = NodeComparer::run(a, b, l, opt);
    late.join();
    c.disconnect();
    REQUIRE_EQ(diff_text(transit[0]), "");
    REQUIRE_EQ(transit[0].in_transit, 1u);

    // Columns left out by the link are listed and do not count.
    TableRule rule;
    rule.source_table = "T";
    rule.columns = {"N", "S"};
    l.tables = {rule};
    sql(b, "UPDATE T SET W = 'otra'");
    opt.recheck_wait_ms = 10;
    const auto subset = NodeComparer::run(a, b, l, opt);
    REQUIRE(subset.size() == 1 && subset[0].diffs.empty() && subset[0].ignored_columns.size() == 11);
    std::cout << "[PASS] comparing nodes: every type, swaps, limits, rows in transit\n";
}

void test_compare_charsets_and_types(const Env& env) {
    Database da(env, "A", "WIN1252"), db(env, "B", "UTF8");
    // Wider types on the other node, as after a partial migration.
    sql(da.conn, "CREATE TABLE P (ID INTEGER NOT NULL PRIMARY KEY, NAME VARCHAR(30), CODE CHAR(5), Q NUMERIC(9,2), G FLOAT, M BLOB SUB_TYPE TEXT, DAY_ DATE)");
    sql(db.conn, "CREATE TABLE P (ID BIGINT NOT NULL PRIMARY KEY, NAME VARCHAR(60), CODE VARCHAR(8), Q NUMERIC(18,4), G DOUBLE PRECISION, M BLOB SUB_TYPE TEXT, DAY_ TIMESTAMP)");
    for (int i = 0; i < 200; ++i) {
        const std::string row = "INSERT INTO P VALUES (" + std::to_string(i) + ", _WIN1252 x'F1616E64FA' || " + std::to_string(i) +
                                ", 'c', 1.50, 0.1, _WIN1252 x'E1E9', DATE '2024-02-29')";
        sql(da.conn, row);
        sql(db.conn, row);
    }
    FbConnection a, b;
    connect_pair_normalized(da.node, db.node, a, b);
    CompareOptions opt;
    opt.recheck_rounds = 0;
    auto r = NodeComparer::run(a, b, link("A", "B"), opt);
    REQUIRE_EQ(r.size(), 1u);
    REQUIRE_EQ(diff_text(r[0]), "");
    REQUIRE(r[0].source_rows == 200 && !r[0].server_side);
    sql(db.conn, "UPDATE P SET NAME = _WIN1252 x'6E616E64FA' || ID WHERE ID = 7"); // no tilde
    sql(db.conn, "UPDATE P SET Q = 1.5001 WHERE ID = 8");
    sql(db.conn, "UPDATE P SET M = _WIN1252 x'61E9' WHERE ID = 9");
    r = NodeComparer::run(a, b, link("A", "B"), opt);
    REQUIRE_EQ(diff_text(r[0]), "[~ID=7 NAME][~ID=8 Q][~ID=9 M]");
    std::cout << "[PASS] comparing nodes with other charsets and column types\n";
}

// Tables that cannot be replicated are named while configuring, with the reason.
void test_tables_that_cannot_replicate(const Env& env) {
    Database d(env, "A");
    const int max = ControlSchema::max_key_bytes(d.conn);
    sql(d.conn, "CREATE TABLE GOOD (ID INTEGER NOT NULL PRIMARY KEY, CODE VARCHAR(10) NOT NULL, V INTEGER)");
    sql(d.conn, "CREATE UNIQUE INDEX GOOD_CODE ON GOOD (CODE)");
    sql(d.conn, "CREATE TABLE NOPK (A INTEGER NOT NULL, B INTEGER)");
    sql(d.conn, "CREATE UNIQUE INDEX NOPK_A ON NOPK (A)");
    sql(d.conn, "CREATE TABLE LOOSE (A INTEGER NOT NULL, B INTEGER)");
    AppConfig cfg;
    cfg.nodes = {d.node, env.node("B")};
    cfg.links = {link("A", "B")};
    auto problems = [&] {
        V out;
        for (const auto& t : Capture::tables_of(cfg, "A", FbMetadataReader::read_all_tables_meta(d.conn), max)) {
            if (!t.problem.empty()) out.push_back(t.name);
        }
        return out;
    };
    REQUIRE((problems() == V{"LOOSE", "NOPK"}));
    cfg.links[0].exclude_tables = {"nopk", "Loose"};
    REQUIRE(problems().empty());
    cfg.links[0].exclude_tables.clear();
    TableRule good, nopk;
    good.source_table = "good";
    nopk.source_table = "NOPK";
    cfg.links[0].tables = {good};
    REQUIRE(problems().empty()); // the others were not asked for
    cfg.links[0].tables = {good, nopk};
    REQUIRE((problems() == V{"NOPK"}));
    cfg.links[0].tables[1].pk_columns = {"A"};
    REQUIRE(problems().empty());
    cfg.links[0].tables[1].pk_columns = {"B"}; // it may be null, and it may repeat
    REQUIRE((problems() == V{"NOPK"}));
    cfg.links[0].tables[1].source_table = "NOBODY";
    REQUIRE((problems() == V{"NOBODY"}));

    // The same in the result of preparing the node, and the rest goes on.
    cfg.links[0].tables.clear();
    const NodeSetup setup = prepare_node(cfg, cfg.nodes[0]);
    REQUIRE_EQ(setup.triggers, 1);
    REQUIRE_EQ(setup.problems.size(), 2u);
    REQUIRE(!setup.problems[0].problem.empty());
    std::cout << "[PASS] tables that cannot replicate are named, with the reason\n";
}

// The permissions that the replication user lacks are named while configuring, with the statements that grant them.
void test_permissions(const Env& env) {
    Database da(env, "A"), db(env, "B");
    FbConnection &a = da.conn, &b = db.conn;
    AppConfig cfg;
    cfg.nodes = {da.node, db.node};
    const std::string user = "PM_T" + env.tag.substr(0, 24), to_user = " TO USER " + user;
    struct User {
        FbConnection &a, &b;
        std::string name;
        bool created = false; // never touches an account that was there before
        ~User() { if (created) for (FbConnection* c : {&a, &b}) try { sql(*c, "DROP USER " + name); return; } catch (...) {} }
    } cleanup{a, b, user};
    for (FbConnection* c : {&a, &b}) {
        const std::string text = "USER " + user + " PASSWORD 'PrmPass6!'";
        try {
            sql(*c, "CREATE " + text);
            cleanup.created = true;
        } catch (const FbError&) {
            if (!cleanup.created) throw; // both databases may share it
        }
    }
    for (auto& n : cfg.nodes) {
        n.user = user;
        n.password = "PrmPass6!";
    }
    for (FbConnection* c : {&a, &b}) {
        sql(*c, "CREATE TABLE NADA (ID INTEGER NOT NULL PRIMARY KEY, V VARCHAR(10) NOT NULL, C COMPUTED BY (ID * 2))");
        sql(*c, "CREATE TABLE LEE (ID INTEGER NOT NULL PRIMARY KEY, V VARCHAR(10))");
        sql(*c, "CREATE TABLE \"Con Nombre\" (ID INTEGER NOT NULL PRIMARY KEY, \"Valor\" VARCHAR(10))");
        sql(*c, "CREATE TABLE COLUMNA (ID INTEGER NOT NULL PRIMARY KEY, V VARCHAR(10))");
        sql(*c, "CREATE TABLE CON_TRIGGER (ID INTEGER NOT NULL PRIMARY KEY)");
        sql(*c, "CREATE TABLE NOPK (ID INTEGER)");      // these two are not replicated
        sql(*c, "CREATE TABLE EXCLUIDA (ID INTEGER NOT NULL PRIMARY KEY)");
        sql(*c, "CREATE TABLE HISTORIAL (ID INTEGER)");
        sql(*c, "CREATE SEQUENCE NUMERADOR");
        // Firebird asks for these permissions although the trigger exits before using them.
        sql(*c, "CREATE TRIGGER CON_TRIGGER_AI FOR CON_TRIGGER AFTER INSERT AS DECLARE N BIGINT; BEGIN"
                " IF (RDB$GET_CONTEXT('USER_SESSION', 'PETRELMESH_ACTIVE') = '1') THEN EXIT;"
                " INSERT INTO HISTORIAL VALUES (NEW.ID); N = NEXT VALUE FOR NUMERADOR; END");
        sql(*c, "INSERT INTO NADA (ID, V) VALUES (1, 'x')");
        sql(*c, "GRANT SELECT ON LEE" + to_user);
        sql(*c, "GRANT ALL ON CON_TRIGGER" + to_user);
        sql(*c, "GRANT SELECT, INSERT, DELETE, UPDATE (V) ON COLUMNA" + to_user);
    }

    REQUIRE(check_permissions(cfg, cfg.nodes[0]).ok()); // no links yet: nothing is needed
    cfg.links = {link("A", "B")};
    cfg.links[0].exclude_tables = {"excluida"};

    // The source only has to read.
    auto rep = check_permissions(cfg, cfg.nodes[0]);
    REQUIRE_EQ(rep.error, "");
    REQUIRE_EQ(rep.user, user);
    REQUIRE((rep.tables == V{"Con Nombre", "NADA"}));
    auto grant = [&](const std::string& what, const std::string& name, const std::string& type = "") {
        return "GRANT " + what + " ON " + type + "\"" + name + "\" TO USER \"" + user + "\"";
    };
    REQUIRE((rep.grants == V{grant("SELECT", "Con Nombre"), grant("SELECT", "NADA")}));

    // The target has to write too, and running what the report says is enough. It takes more than one round because
    // each statement names only the first thing that is missing.
    int rounds = 0;
    for (rep = check_permissions(cfg, cfg.nodes[1]); !rep.ok(); rep = check_permissions(cfg, cfg.nodes[1])) {
        REQUIRE(rep.error.empty() && ++rounds <= 3);
        if (rounds == 1) {
            REQUIRE((rep.tables == V{"COLUMNA", "CON_TRIGGER", "Con Nombre", "LEE", "NADA"}));
            REQUIRE((rep.grants == V{grant("UPDATE", "COLUMNA"), grant("INSERT", "HISTORIAL"), grant("SELECT, INSERT, UPDATE, DELETE", "Con Nombre"),
                                     grant("INSERT, UPDATE, DELETE", "LEE"), grant("SELECT, INSERT, UPDATE, DELETE", "NADA")}));
        } else {
            REQUIRE((rep.tables == V{"CON_TRIGGER"} && rep.grants == V{grant("USAGE", "NUMERADOR", "SEQUENCE ")}));
        }
        for (const auto& g : rep.grants) sql(b, g);
    }
    REQUIRE_EQ(rounds, 2);
    REQUIRE_EQ(number(b, "SELECT COUNT(*) FROM NADA WHERE V = 'x'"), 1); // nothing was run
    REQUIRE_EQ(number(b, "SELECT (SELECT COUNT(*) FROM LEE) + (SELECT COUNT(*) FROM CON_TRIGGER) + (SELECT COUNT(*) FROM HISTORIAL) FROM RDB$DATABASE"), 0);

    // With a list of tables, only those count, under the name that they have on each side.
    TableRule rule;
    rule.source_table = "LEE";
    rule.target_table = "EXCLUIDA";
    cfg.links[0].tables = {rule};
    REQUIRE(check_permissions(cfg, cfg.nodes[0]).ok());
    REQUIRE((check_permissions(cfg, cfg.nodes[1]).tables == V{"EXCLUIDA"}));

    // A link does not send the tables that the opposite one declares one_way, so its target does not write them.
    cfg.links[0].tables.clear();
    cfg.links.push_back(link("B", "A"));
    cfg.links[1].exclude_tables = {"excluida"};
    REQUIRE((check_permissions(cfg, cfg.nodes[0]).tables == V{"COLUMNA", "CON_TRIGGER", "Con Nombre", "LEE", "NADA"}));
    cfg.links[0].conflict = ConflictPolicy::OneWay;
    REQUIRE((check_permissions(cfg, cfg.nodes[0]).tables == V{"Con Nombre", "NADA"}));

    // With them, that user is enough to replicate, although it is not the owner of anything.
    cfg.links = {link("A", "B")};
    cfg.links[0].exclude_tables = {"excluida"};
    cfg.links[0].initial_sync = InitialSync::Replica;
    for (const auto& g : check_permissions(cfg, cfg.nodes[0]).grants) sql(a, g);
    for (const auto& n : cfg.nodes) REQUIRE(prepare_node(cfg, n).permissions.ok());
    {
        Coordinator service(cfg);
        service.start();
        sql(a, "INSERT INTO LEE VALUES (1, 'uno')");
        sql(a, "INSERT INTO CON_TRIGGER VALUES (5)");
        wait_until("a user without privileges replicates", [&] {
            return table(b, "SELECT * FROM LEE") == "1|uno\n" && table(b, "SELECT * FROM CON_TRIGGER") == "5\n";
        });
        REQUIRE_EQ(number(b, "SELECT COUNT(*) FROM HISTORIAL"), 0);
    }

    auto broken = cfg.nodes[1];
    broken.database += ".missing";
    rep = check_permissions(cfg, broken);
    REQUIRE(!rep.ok() && !rep.error.empty() && rep.grants.empty());
    broken.user = "sysdba"; // it can do everything: there is nothing to look at
    REQUIRE(check_permissions(cfg, broken).ok());
    std::cout << "[PASS] the permissions that are missing are named, and with them any user can replicate\n";
}

void test_application_triggers(const Env& env) {
    Database d(env, "A");
    FbConnection& c = d.conn;
    sql(c, "CREATE TABLE PRODUCTS (ID INTEGER NOT NULL PRIMARY KEY, PRICE NUMERIC(9,2))");
    sql(c, "CREATE TABLE HISTORY (ID BIGINT NOT NULL PRIMARY KEY, PRODUCT INTEGER)");
    sql(c, "CREATE SEQUENCE GEN_HISTORY");
    sql(c, "CREATE TRIGGER PRODUCTS_AU FOR PRODUCTS AFTER UPDATE AS\n-- BEGIN of the work\nDECLARE X INTEGER;\nBEGIN\n  X = NEW.ID;\n"
           "  INSERT INTO HISTORY VALUES (NEXT VALUE FOR GEN_HISTORY, :X);\nEND");
    AppConfig cfg;
    cfg.nodes = {d.node, env.node("B")};
    cfg.links = {link("A", "B")};
    prepare_node(cfg, d.node);
    sql(c, "INSERT INTO PRODUCTS VALUES (1, 10)");

    auto audit = SchemaAudit::audit_business_triggers(c, "REPLIC");
    REQUIRE_EQ(audit.size(), 1u); // those of PetrelMesh are not listed
    REQUIRE(audit[0].trigger.name == "PRODUCTS_AU" && !audit[0].has_guard);
    sql(c, audit[0].patched_ddl);
    audit = SchemaAudit::audit_business_triggers(c, "REPLIC");
    REQUIRE(audit.size() == 1 && audit[0].has_guard);
    sql(c, "UPDATE PRODUCTS SET PRICE = 11");
    REQUIRE_EQ(number(c, "SELECT COUNT(*) FROM HISTORY"), 1); // the application still gets its work done
    c.set_session_context("PETRELMESH_ACTIVE", "1");
    sql(c, "UPDATE PRODUCTS SET PRICE = 12");
    REQUIRE_EQ(number(c, "SELECT COUNT(*) FROM HISTORY"), 1); // and replication does not repeat it

    // The guard goes in the trigger itself, not in a function that it declares.
    sql(c, "CREATE TRIGGER HISTORY_AI FOR HISTORY AFTER INSERT AS\nDECLARE FUNCTION TWICE (N INTEGER) RETURNS INTEGER AS BEGIN RETURN N * 2; END\n"
           "BEGIN\n  RDB$SET_CONTEXT('USER_SESSION', 'TWICE', TWICE(NEW.PRODUCT));\nEND");
    for (const auto& a : SchemaAudit::audit_business_triggers(c, "REPLIC", {"HISTORY"})) sql(c, a.patched_ddl);
    sql(c, "INSERT INTO HISTORY VALUES (-1, 21)");
    REQUIRE_EQ(number(c, "SELECT COUNT(*) FROM RDB$DATABASE WHERE RDB$GET_CONTEXT('USER_SESSION', 'TWICE') IS NOT NULL"), 0);
    c.set_session_context("PETRELMESH_ACTIVE", "0");
    sql(c, "INSERT INTO HISTORY VALUES (-2, 21)");
    REQUIRE_EQ(number(c, "SELECT CAST(RDB$GET_CONTEXT('USER_SESSION', 'TWICE') AS INTEGER) FROM RDB$DATABASE"), 42);

    // Triggers that would alter the rows that arrive: only in the tables that the node receives.
    sql(c, "CREATE TRIGGER PRODUCTS_BU FOR PRODUCTS BEFORE UPDATE AS BEGIN NEW.PRICE = NEW.PRICE * 2; END");
    sql(c, "CREATE TRIGGER PRODUCTS_BI FOR PRODUCTS BEFORE INSERT AS BEGIN IF (NEW.ID IS NULL) THEN NEW.ID = NEXT VALUE FOR GEN_HISTORY; END");
    REQUIRE(prepare_node(cfg, d.node).altering_triggers.empty());
    cfg.links.push_back(link("B", "A"));
    const auto altering = prepare_node(cfg, d.node).altering_triggers;
    REQUIRE_EQ(altering.size(), 1u);
    REQUIRE(altering[0].table == "PRODUCTS" && altering[0].name == "PRODUCTS_BU" && altering[0].columns == std::vector<std::string>{"PRICE"});

    bool found = false;
    for (const auto& s : SchemaAudit::audit_sequences(c)) {
        REQUIRE(s.name.rfind("REPL_", 0) != 0);
        if (s.name == "GEN_HISTORY") found = s.collision_risk && s.increment == 1;
    }
    REQUIRE(found);
    std::cout << "[PASS] triggers of the application that would repeat their work, and sequences that would collide\n";
}

void test_connection(const Env& env) {
    // A password never ends up in an error message.
    Database d(env, "ñandú", "ISO8859_1"); // a file name with accents
    try {
        sql(d.conn, "CREATE USER BADU PASSWORD 'TopSecretPass99' INVALID_CLAUSE");
        REQUIRE(false);
    } catch (const FbError& ex) {
        REQUIRE(std::string(ex.what()).find("TopSecretPass99") == std::string::npos);
        REQUIRE(std::string(ex.what()).find("***") != std::string::npos);
    }
    std::cout << "[PASS] file names with accents, and no passwords in the errors\n";
}

// ---------------------------------------------------------------------------------------------------------------------

struct Response {
    int status = 0;
    std::string headers, body;
    JsonValue json() const { return JsonValue::parse(body); }
};

struct Client {
    int port = 0;
    std::string headers; // sent with every request

    Response raw(const std::string& request) const {
#ifdef _WIN32
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        REQUIRE(s != INVALID_SOCKET);
#else
        int s = socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(s >= 0);
#endif
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<uint16_t>(port));
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        REQUIRE(connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        send(s, request.data(), static_cast<int>(request.size()), 0);
        std::string all;
        char buf[4096];
        for (int n; (n = static_cast<int>(recv(s, buf, sizeof(buf), 0))) > 0;) all.append(buf, static_cast<size_t>(n));
#ifdef _WIN32
        closesocket(s);
#else
        close(s);
#endif
        Response r;
        const size_t end = all.find("\r\n\r\n");
        REQUIRE(end != std::string::npos && all.rfind("HTTP/1.1 ", 0) == 0);
        r.status = std::stoi(all.substr(9, 3));
        r.headers = all.substr(0, end);
        r.body = all.substr(end + 4);
        return r;
    }
    std::string head(const std::string& method, const std::string& path, const std::string& extra = "") const {
        return method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) + "\r\n" + headers + extra + "Connection: close\r\n";
    }
    Response get(const std::string& path, const std::string& extra = "") const { return raw(head("GET", path, extra) + "\r\n"); }
    Response send_body(const std::string& method, const std::string& path, const std::string& body = "{}", const std::string& extra = "") const {
        return raw(head(method, path, extra) + "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
    }
    Response post(const std::string& path, const std::string& body = "{}", const std::string& extra = "") const { return send_body("POST", path, body, extra); }
};

void set_env(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    if (*value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

AppConfig web_config() {
    AppConfig cfg;
    cfg.general.instance_name = "pruebas";
    cfg.general.use_events = false;
    cfg.web.port = 0; // any
    return cfg;
}

void test_web_security(const Env& env) {
    Database d(env, "A");
    AppConfig cfg = web_config();
    cfg.nodes = {d.node};
    cfg.web.auth_token = "env:PETRELMESH_TEST_TOKEN";
    Coordinator service(cfg);
    HttpServer web(service, cfg.web);
    // Without the secret that the configuration names, it does not start open to everybody.
    set_env("PETRELMESH_TEST_TOKEN", "");
    bool refused = false;
    try { web.start(); } catch (const std::exception&) { refused = true; }
    REQUIRE(refused && !web.is_running());
    set_env("PETRELMESH_TEST_TOKEN", "Token99");
    web.start();
    const Client anyone{web.actual_port(), ""}, us{web.actual_port(), "Authorization: Bearer Token99\r\n"};

    for (const auto& r : {anyone.get("/"), anyone.get("/api/health")}) {
        REQUIRE_EQ(r.status, 200);
        for (const char* h : {"X-Content-Type-Options: nosniff", "X-Frame-Options: DENY", "Referrer-Policy: no-referrer"}) {
            REQUIRE(r.headers.find(h) != std::string::npos);
        }
    }
    REQUIRE(anyone.get("/").headers.find("Content-Security-Policy:") != std::string::npos);
    for (const char* path : {"/api/status", "//api/status", "/api/config", "/api/logs", "/api/conflicts"}) REQUIRE_EQ(anyone.get(path).status, 401);
    for (const char* path : {"/api/purge", "//api/purge", "/api/links/X/pause"}) REQUIRE_EQ(anyone.post(path).status, 401);
    REQUIRE_EQ(anyone.post("/api/purge", "{}", "Authorization: Bearer wrong\r\n").status, 401);
    REQUIRE_EQ(us.get("/api/status").status, 200);
    REQUIRE_EQ(us.post("/api/purge").status, 200);
    // Another site, through the browser of somebody who is allowed in.
    REQUIRE_EQ(us.post("/api/purge", "{}", "Origin: http://evil.example\r\n").status, 403);
    REQUIRE_EQ(us.post("/api/purge", "{}", "Referer: http://evil.example/x\r\n").status, 403);
    REQUIRE_EQ(us.post("/api/purge", "{}", "Sec-Fetch-Site: cross-site\r\n").status, 403);
    REQUIRE_EQ(us.raw("GET /api/status HTTP/1.1\r\nHost: evil.example\r\nConnection: close\r\n\r\n").status, 403);
    {
        // Behind a proxy with HTTPS, which may keep the name that the browser used or not.
        WebConfig front = cfg.web;
        front.public_url = "https://Panel.example";
        HttpServer behind(service, front);
        behind.start();
        const Client c{behind.actual_port(), "Authorization: Bearer Token99\r\n"};
        REQUIRE_EQ(c.post("/api/purge", "{}", "Origin: https://panel.example\r\nSec-Fetch-Site: same-origin\r\n").status, 200);
        REQUIRE_EQ(c.raw("GET /api/status HTTP/1.1\r\nHost: panel.example\r\n" + c.headers + "Connection: close\r\n\r\n").status, 200);
        REQUIRE_EQ(c.raw("GET /api/status HTTP/1.1\r\nHost: evil.example\r\n" + c.headers + "Connection: close\r\n\r\n").status, 403);
        REQUIRE_EQ(c.post("/api/purge", "{}", "Origin: https://evil.example\r\n").status, 403);
        REQUIRE_EQ(c.post("/api/purge", "{}", "Origin: http://panel.example\r\n").status, 403);
        REQUIRE_EQ(c.post("/api/purge", "{}", "Referer: https://panel.example/\r\n").status, 200);
        behind.stop();
    }
    // Requests that two programs could understand differently.
    REQUIRE_EQ(us.raw(us.head("POST", "/api/purge") + "Content-Length: 2\r\nContent-Length: 2\r\n\r\n{}").status, 400);
    REQUIRE_EQ(us.raw(us.head("POST", "/api/purge") + "Transfer-Encoding: chunked\r\n\r\n0\r\n\r\n").status, 400);

    // Passwords are never shown, and the one that is saved is not used against another database.
    const auto shown = us.get("/api/config").body;
    REQUIRE(shown.find("has_password") != std::string::npos && shown.find("\"password\"") == std::string::npos);
    REQUIRE_EQ(us.post("/api/nodes/A/test").status, 200);
    JsonValue other = JsonValue::object();
    other["node"] = JsonValue::object();
    other["node"]["database"] = env.database("other");
    REQUIRE(us.post("/api/nodes/A/test", other.dump()).status != 200);
    // A node that is not saved can be tried, but not changed.
    JsonValue unsaved = JsonValue::object();
    unsaved["node"] = JsonValue::object();
    unsaved["node"]["id"] = "NEW";
    unsaved["node"]["database"] = d.node.database;
    unsaved["node"]["user"] = d.node.user;
    unsaved["node"]["password"] = d.node.password;
    REQUIRE_EQ(us.post("/api/nodes/NEW/test", unsaved.dump()).status, 200);
    REQUIRE_EQ(us.post("/api/nodes/NEW/init-db", unsaved.dump()).status, 404);
    REQUIRE(!ControlSchema::is_installed(d.conn));

    // If the secret disappears while running, nobody gets in.
    set_env("PETRELMESH_TEST_TOKEN", "");
    REQUIRE_EQ(us.get("/api/status").status, 503);
    web.stop();
    std::cout << "[PASS] the web server only obeys who it should\n";
}

// Everything that the panel does, from an empty configuration to solving a conflict.
void test_web_panel(const Env& env) {
    Database da(env, "A"), db(env, "B");
    FbConnection &a = da.conn, &b = db.conn;
    for (FbConnection* c : {&a, &b}) {
        sql(*c, "CREATE TABLE BANNED (ID INTEGER)");
        sql(*c, "CREATE TABLE CUSTOMER (ID INTEGER NOT NULL PRIMARY KEY, NAME VARCHAR(40),"
                " CONSTRAINT NOT_BANNED CHECK (NOT EXISTS (SELECT 1 FROM BANNED B WHERE B.ID = CUSTOMER.ID)))");
    }
    sql(a, "INSERT INTO CUSTOMER VALUES (1, 'uno')");
    sql(b, "INSERT INTO CUSTOMER VALUES (1, 'otro')");

    AppConfig cfg = web_config();
    cfg.nodes = {da.node, db.node};
    Coordinator service(cfg);
    const std::string file = (env.tmp / "panel.toml").string();
    service.set_config_path(file);
    service.start();
    HttpServer web(service, cfg.web);
    web.start();
    const Client http{web.actual_port(), ""};
    REQUIRE(http.get("/").body.find("PetrelMesh") != std::string::npos);

    // Links are added, and the file keeps the passwords that the page never saw.
    JsonValue edited = http.get("/api/config").json();
    JsonValue links = JsonValue::array();
    for (const auto& [from, to] : std::vector<std::pair<std::string, std::string>>{{"A", "B"}, {"B", "A"}}) {
        JsonValue l = JsonValue::object();
        l["id"] = from + "-" + to;
        l["source"] = from;
        l["target"] = to;
        l["poll_interval_ms"] = 200;
        l["conflict"] = "manual";
        links.push_back(std::move(l));
    }
    edited["links"] = links;
    edited["general"]["retention_days"] = 45;
    REQUIRE_EQ(http.send_body("PUT", "/api/config", edited.dump()).status, 200);
    const AppConfig saved = load_config_toml(file);
    REQUIRE(saved.links.size() == 2 && saved.links[0].conflict == ConflictPolicy::Manual && saved.links[0].initial_sync == InitialSync::Ask);
    REQUIRE_EQ(saved.nodes[0].password, da.node.password);
    REQUIRE_EQ(service.config_copy().general.retention_days, 45);
    edited["links"].as_array()[0]["conflict"] = "whatever";
    REQUIRE_EQ(http.send_body("PUT", "/api/config", edited.dump()).status, 400);
    REQUIRE_EQ(load_config_toml(file).links.size(), 2u);

    // The nodes are prepared while the service runs.
    for (const char* id : {"A", "B"}) {
        const std::string node = std::string("/api/nodes/") + id;
        REQUIRE(!http.post(node + "/test").json().find("prepared")->as_bool());
        const Response r = http.post(node + "/init-db");
        REQUIRE_EQ(r.status, 200);
        const JsonValue j = r.json();
        REQUIRE_EQ(j.find("triggers")->as_int(0), 1);
        REQUIRE_EQ(j.find("table_problems")->as_array().at(0).find("table")->as_string(), "BANNED"); // it has no key
        REQUIRE(http.post(node + "/test").json().find("prepared")->as_bool());
        REQUIRE(http.get(node + "/schema").body.find("CUSTOMER") != std::string::npos);
        REQUIRE_EQ(http.get(node + "/audit-triggers").status, 200);
        REQUIRE_EQ(http.get(node + "/audit-sequences").status, 200);
    }
    REQUIRE_EQ(http.post("/api/nodes/A/no-such-action").status, 404);

    auto state = [&](const std::string& id) {
        const JsonValue j = http.get("/api/status").json(); // named: the loop needs it alive
        for (const auto& l : j.find("links")->as_array()) if (l.find("id")->as_string() == id) return l.find("state")->as_string();
        return std::string("absent");
    };
    wait_until("the link asks what to do", [&] { return state("A-B") == "NEEDS_DECISION" && state("B-A") == "NEEDS_DECISION"; });
    REQUIRE_EQ(table(b, "SELECT * FROM CUSTOMER"), "1|otro\n");
    REQUIRE_EQ(http.post("/api/links/A-B/sync", "{\"mode\":\"nonsense\"}").status, 400);
    REQUIRE_EQ(http.post("/api/links/NONE/sync", "{\"mode\":\"merge\"}").status, 400);
    REQUIRE_EQ(http.post("/api/links/A-B/sync", "{\"mode\":\"merge\"}").status, 200);
    wait_until("the answer is obeyed", [&] { return state("A-B") == "RUNNING" && state("B-A") == "RUNNING" && table(b, "SELECT * FROM CUSTOMER") == "1|uno\n"; });

    // Both edit the same row while the links are paused.
    for (const char* id : {"A-B", "B-A"}) REQUIRE_EQ(http.post(std::string("/api/links/") + id + "/pause").status, 200);
    REQUIRE_EQ(state("A-B"), "PAUSED");
    sql(b, "UPDATE CUSTOMER SET NAME = 'de B'");
    std::this_thread::sleep_for(std::chrono::milliseconds(1200)); // the clock tells which is the last one
    sql(a, "UPDATE CUSTOMER SET NAME = 'de A'");
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    for (const char* id : {"A-B", "B-A"}) REQUIRE_EQ(http.post(std::string("/api/links/") + id + "/resume").status, 200);
    auto conflicts = [&] { return http.get("/api/conflicts").json().find("items")->as_array(); };
    wait_until("the conflict is noted", [&] { return conflicts().size() == 1 && table(b, "SELECT * FROM CUSTOMER") == "1|de A\n"; });
    const JsonValue c = conflicts()[0];
    REQUIRE_EQ(c.find("node")->as_string(), "B");
    REQUIRE_EQ(c.find("winner")->as_string(), "A");
    REQUIRE_EQ(c.find("status")->as_string(), "O");
    REQUIRE_EQ(c.find("lost_row")->as_string(), "{\"ID\":\"1\",\"NAME\":\"de B\"}");
    const std::string conflict = "/api/conflicts/B/" + std::to_string(c.find("id")->as_int(0));
    REQUIRE_EQ(http.post(conflict + "/nonsense").status, 400);
    REQUIRE_EQ(http.post(conflict + "/restore").status, 200);
    wait_until("the lost edit is back everywhere", [&] { return table(a, "SELECT * FROM CUSTOMER") == "1|de B\n"; });
    REQUIRE_EQ(conflicts()[0].find("status")->as_string(), "R");
    REQUIRE_EQ(http.post("/api/conflicts/B/999/resolve").status, 404);

    // A row that the target rejects waits there, with the reason, until somebody solves it.
    sql(b, "INSERT INTO BANNED VALUES (2)");
    sql(a, "INSERT INTO CUSTOMER VALUES (2, 'dos')");
    auto owed = [&] { return http.get("/api/owed").json().find("items")->as_array(); };
    wait_until("the rejected row is listed", [&] { const auto l = owed(); return l.size() == 1 && l[0].find("error")->as_string().find("NOT_BANNED") != std::string::npos; });
    const JsonValue o = owed()[0];
    REQUIRE_EQ(o.find("key")->as_string(), "2");
    sql(b, "DELETE FROM BANNED");
    JsonValue row = JsonValue::object();
    for (const char* k : {"node", "link", "key_hex"}) row[k] = o.find(k)->as_string();
    row["table_number"] = o.find("table_number")->as_int(0);
    REQUIRE_EQ(http.post("/api/owed/retry", row.dump()).json().find("rows")->as_int(0), 1);
    wait_until("it is applied", [&] { return owed().empty() && table(b, "SELECT NAME FROM CUSTOMER WHERE ID = 2") == "dos\n"; }, 8);
    REQUIRE(http.post("/api/owed/retry-all").json().find("ok")->as_bool());

    REQUIRE(http.get("/api/logs").body.find("lines") != std::string::npos);
    REQUIRE_EQ(http.get("/api/nothing").status, 404);
    web.stop();
    service.stop();
    std::cout << "[PASS] the web panel configures, prepares, decides, and solves conflicts and rejected rows\n";
}

} // namespace

int main(int argc, char** argv) {
    return run_tests(argc, argv, {
        {"compare", test_compare},
        {"compare_charsets_and_types", test_compare_charsets_and_types},
        {"tables_that_cannot_replicate", test_tables_that_cannot_replicate},
        {"permissions", test_permissions},
        {"application_triggers", test_application_triggers},
        {"connection", test_connection},
        {"web_security", test_web_security},
        {"web_panel", test_web_panel},
    });
}
