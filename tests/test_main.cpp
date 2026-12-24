#include "core/config.hpp"
#include "core/json.hpp"
#include "core/logger.hpp"
#include "core/messages.hpp"
#include "engine/coordinator.hpp"
#include "engine/schema_mapping.hpp"
#include "fb/fb_values.hpp"
#include "schema/capture.hpp"
#include "schema/row_key.hpp"
#include "schema/schema_audit.hpp"
#include "schema/sql_name.hpp"
#include "web/http_server.hpp"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

#define REQUIRE(cond) do { if (!(cond)) { std::cerr << "FAILED: " #cond " at line " << __LINE__ << "\n"; std::exit(1); } } while(0)
#ifdef assert
#undef assert
#endif
#define assert(cond) REQUIRE(cond)

using namespace petrelmesh;

static void test_fit_text_or_throw() {
    assert(fit_text_or_throw("abc", 3, "VARCHAR") == "abc");
    assert(fit_text_or_throw("ab ", 3, "VARCHAR") == "ab ");       // fits: blanks preserved
    assert(fit_text_or_throw("abc     ", 3, "VARCHAR") == "abc");  // only padding dropped
    assert(fit_text_or_throw("a       ", 3, "CHAR") == "a  ");
    bool threw = false;
    try { fit_text_or_throw("abcd  ", 3, "VARCHAR"); } catch (const std::runtime_error&) { threw = true; }
    assert(threw);
    std::cout << "[PASS] test_fit_text_or_throw\n";
}

static void test_json() {
    JsonValue obj = JsonValue::object();
    obj["code"] = "57028";
    obj["price"] = 123.45;
    obj["active"] = true;
    obj["text"] = "WIDGET \"PRO\" Ñandú";
    JsonValue arr = JsonValue::array();
    arr.push_back(1);
    arr.push_back(2);
    obj["items"] = arr;

    std::string dumped = obj.dump();
    auto parsed = JsonValue::parse(dumped);
    assert(parsed.is_object());
    assert(parsed.find("code")->as_string() == "57028");
    assert(parsed.find("active")->as_bool() == true);
    assert(parsed.find("text")->as_string() == "WIDGET \"PRO\" Ñandú");
    assert(parsed.find("items")->as_array().size() == 2);

    // Raw ISO8859-1 bytes in PK_JSON
    std::string latin1_json = "{\"NAME\":\"BRANCH \xD1" "AND\xDA\"}";
    auto p2 = JsonValue::parse(latin1_json);
    assert(p2.find("NAME")->as_string() == "BRANCH \xD1" "AND\xDA");

    // Reject unescaped control chars (< 0x20)
    bool ctrl_threw = false;
    try { (void)JsonValue::parse("{\"k\":\"a\nb\"}"); } catch (const JsonError&) { ctrl_threw = true; }
    assert(ctrl_threw);

    // Enforce nesting depth limit (max 64)
    std::string ok_deep = std::string(64, '[') + std::string(64, ']');
    auto p3 = JsonValue::parse(ok_deep);
    assert(p3.is_array());
    bool depth_threw = false;
    try { (void)JsonValue::parse(std::string(65, '[') + std::string(65, ']')); } catch (const JsonError&) { depth_threw = true; }
    assert(depth_threw);
    std::cout << "[PASS] test_json\n";
}

static void test_toml_config() {
    const std::string toml = R"TOML(
[general]
instance_name = "TestCluster"
gc_interval_sec = 120
retention_days = 45
max_offline_days = 20
clock_warn_sec = 5
clock_max_sec = 60
use_events = false

[web]
enabled = true
host = "127.0.0.1"
port = 8099
auth_token = "secret123"

[[nodes]]
id = "N1"
database = "localhost:C:\\fbdata\\a.fdb"
user = "REPLIC"
password = "pw1"
charset = "ISO8859_1"
auth_client = "Srp,Legacy_Auth"

[[nodes]]
id = "N2"
database = "db-hq.example.local:/var/lib/firebird/5.0/data/b.fdb"
user = "REPLIC"
password = "pw2"
charset = "UTF8"

[[links]]
id = "N1-N2"
description = "Test link"
source = "N1"
target = "N2"
poll_interval_ms = 1500
batch_size = 250
conflict = "manual"
initial_sync = "merge"
fk_max_depth = 3
use_batch_api = false
exclude_tables = ["TMP_LOG", "CACHE_ITEMS"]

[[links.tables]]
source_table = "PRODUCTS"
target_table = "PRODUCTS_DEST"
pk_columns = ["CODE"]
columns = ["CODE", "SALE_PRICE"]
column_map = { SALE_PRICE = "PRICE" }
conflict = "one_way"
)TOML";

    // As read, and again after being written and read.
    const AppConfig read = parse_config_toml(toml);
    for (const AppConfig& cfg : {read, parse_config_toml(serialize_config_toml(read))}) {
        assert(cfg.general.instance_name == "TestCluster");
        assert(cfg.general.gc_interval_sec == 120 && cfg.general.retention_days == 45 && cfg.general.max_offline_days == 20);
        assert(cfg.general.clock_warn_sec == 5 && cfg.general.clock_max_sec == 60 && !cfg.general.use_events);
        assert(cfg.web.port == 8099 && cfg.web.auth_token == "secret123");
        assert(cfg.nodes.size() == 2);
        assert(cfg.nodes[0].database == "localhost:C:\\fbdata\\a.fdb" && cfg.nodes[0].auth_client == "Srp,Legacy_Auth");
        assert(cfg.links.size() == 1);
        const LinkConfig& l = cfg.links[0];
        assert(l.id == "N1-N2" && l.poll_interval_ms == 1500 && l.batch_size == 250 && l.fk_max_depth == 3 && !l.use_batch_api);
        assert(l.conflict == ConflictPolicy::Manual && l.initial_sync == InitialSync::Merge && l.exclude_tables.size() == 2);
        assert(l.tables.size() == 1);
        const TableRule& t = l.tables[0];
        assert(t.target_table == "PRODUCTS_DEST" && t.pk_columns == std::vector<std::string>{"CODE"});
        assert((t.columns == std::vector<std::string>{"CODE", "SALE_PRICE"}) && t.column_map.at("SALE_PRICE") == "PRICE");
        assert(t.conflict == ConflictPolicy::OneWay);
        assert(policy_of(l, "products") == ConflictPolicy::OneWay && policy_of(l, "OTHER") == ConflictPolicy::Manual);
    }

    // Validation checks
    auto expect_invalid = [](const std::string& bad_toml) {
        bool threw = false;
        try { parse_config_toml(bad_toml); } catch (const ConfigError&) { threw = true; }
        assert(threw);
    };
    expect_invalid("[[nodes]]\nid=\"A\"\ndatabase=\"a.fdb\"\n[[nodes]]\nid=\"A\"\ndatabase=\"b.fdb\"\n");
    expect_invalid("[[nodes]]\nid=\"A\"\ndatabase=\"a.fdb\"\n[[links]]\nid=\"L\"\nsource=\"A\"\ntarget=\"A\"\n");
    expect_invalid("[[nodes]]\nid=\"A\"\ndatabase=\"a.fdb\"\n[[nodes]]\nid=\"B\"\ndatabase=\"b.fdb\"\n[[links]]\nid=\"L\"\nsource=\"A\"\ntarget=\"B\"\nbatch_size=0\n");
    expect_invalid("[general]\nclock_warn_sec=0\n");
    expect_invalid("[general]\nclock_warn_sec=10\nclock_max_sec=5\n");
    expect_invalid("[general]\nmax_offline_days=0\n");
    expect_invalid("[[nodes]]\nid=\"A\"\ndatabase=\"a.fdb\"\n[[nodes]]\nid=\"B\"\ndatabase=\"b.fdb\"\n[[links]]\nid=\"L\"\nsource=\"A\"\ntarget=\"B\"\ninitial_sync=\"bad_mode\"\n");
    expect_invalid("[general]\nretention_days=0\n"); // deletions have to be remembered for some time
    expect_invalid("[links.tables]\nsource_table=\"X\"\n");
    expect_invalid("[nodes]\nid=\"A\"\ndatabase=\"a.fdb\"\n");
    expect_invalid("[[nodes]]\nid=\"A\"\ndatabase=\"a.fdb\"\n[[links]]\n");
    expect_invalid("[[nodes]]\nid=\"A\"\ndatabase=\"a.fdb\"\n[[nodes]]\nid=\"B\"\ndatabase=\"b.fdb\"\n[[links]]\nid=\"L\"\nsource=\"A\"\ntarget=\"B\"\nconflict=\"bad_mode\"\n");
    expect_invalid("[[nodes]]\nid=\"NODE_ID_LONGER_THAN_32_CHARACTERS_XX\"\ndatabase=\"a.fdb\"\n");
    // S1: non-loopback HTTP bind requires auth_token when web.enabled = true
    expect_invalid("[web]\nenabled = true\nhost = \"0.0.0.0\"\n");
    expect_invalid("[web]\nenabled = true\nhost = \"192.168.1.50\"\n");
    expect_invalid("[web]\nenabled = true\nhost = \"\"\n");
    expect_invalid("[web]\nenabled = true\nhost = \"127.evil.com\"\n");
    expect_invalid("[web]\nenabled = true\nhost = \"127.0.0.999\"\n");
    expect_invalid("[web]\nenabled = true\nhost = \"127.1\"\n");
    {
        AppConfig web_loop = parse_config_toml("[web]\nenabled = true\nhost = \"127.0.1.1\"\n");
        assert(web_loop.web.host == "127.0.1.1");
        AppConfig web_tok = parse_config_toml("[web]\nenabled = true\nhost = \"0.0.0.0\"\nauth_token = \"tok123\"\n");
        assert(web_tok.web.auth_token == "tok123");
        AppConfig web_off = parse_config_toml("[web]\nenabled = false\nhost = \"0.0.0.0\"\n");
        assert(!web_off.web.enabled);
    }
    // DPB CR/LF injection guard
    expect_invalid("[[nodes]]\nid=\"A\"\ndatabase=\"a.fdb\"\nwire_crypt=\"Enabled\\nSecurityDatabase=x\"\n");
    expect_invalid("[[nodes]]\nid=\"A\"\ndatabase=\"a.fdb\"\nauth_client=\"Srp\\rAuthServer=x\"\n");

    // env: secret indirection (T-1)
#ifdef _WIN32
    _putenv_s("PM_TEST_ENV_PASS", "EnvSecret42!");
#else
    setenv("PM_TEST_ENV_PASS", "EnvSecret42!", 1);
#endif
    assert(resolve_secret_value("env:PM_TEST_ENV_PASS") == "EnvSecret42!");
    assert(resolve_secret_value("env:PM_MISSING_VAR_XYZ").empty());
    assert(resolve_secret_value("LiteralPass") == "LiteralPass");

    AppConfig env_cfg = parse_config_toml("[[nodes]]\nid=\"N1\"\ndatabase=\"a.fdb\"\npassword=\"env:PM_TEST_ENV_PASS\"\n");
    assert(env_cfg.nodes[0].password == "env:PM_TEST_ENV_PASS");
    assert(serialize_config_toml(env_cfg).find("password = \"env:PM_TEST_ENV_PASS\"") != std::string::npos);

    // web.public_url: only an origin, and never without a token
    {
        const std::string token = "[web]\nauth_token = \"t\"\n";
        assert(parse_config_toml(serialize_config_toml(parse_config_toml(token + "public_url = \"https://p.example\"\n"))).web.public_url == "https://p.example");
        for (const std::string& bad : {std::string("[web]\npublic_url = \"https://p.example\"\n"), token + "public_url = \"p.example\"\n",
                                       token + "public_url = \"https://p.example/x\"\n", token + "public_url = \"https://\"\n"}) {
            bool refused = false;
            try { parse_config_toml(bad); } catch (const ConfigError&) { refused = true; }
            assert(refused);
        }
    }

    // web.language parsing, normalization, round-trip, and validation
    assert(parse_config_toml("[web]\n").web.language == "auto");
    {
        AppConfig lang_cfg = parse_config_toml("[web]\nlanguage = \"ES\"\n");
        assert(lang_cfg.web.language == "es");
        std::string lang_ser = serialize_config_toml(lang_cfg);
        assert(lang_ser.find("language = \"es\"") != std::string::npos);
        assert(parse_config_toml(lang_ser).web.language == "es");
        assert(parse_config_toml("[web]\nlanguage = \"EN\"\n").web.language == "en");
    }
    expect_invalid("[web]\nlanguage = \"fr\"\n");

    // Two links between the same nodes that contradict each other
    auto pair = [](const std::string& ab, const std::string& ba) {
        return "[[nodes]]\nid=\"A\"\ndatabase=\"a.fdb\"\n[[nodes]]\nid=\"B\"\ndatabase=\"b.fdb\"\n"
               "[[links]]\nid=\"A-B\"\nsource=\"A\"\ntarget=\"B\"\n" + ab + "[[links]]\nid=\"B-A\"\nsource=\"B\"\ntarget=\"A\"\n" + ba;
    };
    const std::string one_way = "conflict=\"one_way\"\n", replica = "initial_sync=\"replica\"\n", merge = "initial_sync=\"merge\"\n";
    const std::string rule = "[[links.tables]]\nsource_table=\"T\"\n", again = "[[links]]\nid=\"AGAIN\"\nsource=\"A\"\ntarget=\"B\"\n";
    expect_invalid(pair(one_way, one_way));
    expect_invalid(pair(rule + one_way, one_way));
    expect_invalid(pair(replica, replica));
    expect_invalid(pair(merge, replica));
    parse_config_toml(pair(one_way, ""));
    parse_config_toml(pair(replica, ""));
    parse_config_toml(pair(merge, merge));
    expect_invalid(pair("", again)); // the same direction twice
    parse_config_toml(pair("", again + "enabled=false\n"));

    std::cout << "[PASS] test_toml_config\n";
}

static ColumnMeta column(const char* name, int type, int length, bool nullable = false) {
    ColumnMeta c;
    c.name = name;
    c.field_type = type;
    c.length = c.char_length = length;
    c.nullable = nullable;
    return c;
}

static void test_row_keys() {
    TableMeta t;
    t.name = "ITEMS";
    t.columns = {column("ID", 8, 4), column("CODE", 37, 20), column("MAYBE", 8, 4, true), column("PICTURE", 261, 8)};
    t.columns[1].charset = "WIN1252";
    t.unique_keys = {{"ID"}, {"CODE", "MAYBE"}};
    auto fails = [&](const std::vector<std::string>& key, int max = 1000) { return !RowKey::problem(t, key, max).empty(); };
    assert(!fails({"ID"}));
    assert(!fails({"ID", "CODE"}));
    assert(fails({}));
    assert(fails({"NONE"}));
    assert(fails({"CODE", "MAYBE"}));  // may be null
    assert(fails({"ID", "PICTURE"}));
    assert(fails({"CODE"}));           // may repeat
    assert(fails({"ID", "CODE"}, 30)); // does not fit
    const RowKey exact(t, {"ID", "CODE"});
    t.columns[1].collation_flags = 6;  // ignores case and accents, and it is not known which ones
    assert(fails({"ID", "CODE"}));
    t.columns[1].accents = {{"\xC1", "A"}, {"\xD1", "N"}};
    assert(!fails({"ID", "CODE"}));
    const RowKey folded(t, {"ID", "CODE"});
    assert(folded.sql("").find("x'C1', x'41'), x'D1', x'4E')") != std::string::npos);
    assert(!folded.same_format(exact) && !folded.same_equality(exact) && folded.same_equality(folded));
    assert(exact.exact_sql() == exact.match_sql() && exact.exact_params("5|A").size() == 2);
    assert(folded.exact_sql() != folded.match_sql() && folded.exact_params("5|A").back() == "5|A");
    std::cout << "[PASS] test_row_keys\n";
}

static void test_application_triggers() {
    assert(SchemaAudit::decode_trigger_type(4) == "AFTER UPDATE");
    assert(SchemaAudit::decode_trigger_type(999).empty());
    TriggerInfo biz;
    biz.name = "PRODUCTS_AU0";
    biz.table_name = "PRODUCTS";
    biz.type = 4; // AFTER UPDATE
    biz.source = "AS\n-- comment with BEGIN inside\nDECLARE VARIABLE X INT;\nBEGIN\n  X = 1;\nEND";
    assert(!SchemaAudit::trigger_has_guard(biz.source, "REPLIC"));
    const std::string patched = SchemaAudit::generate_patched_trigger_ddl(biz);
    assert(SchemaAudit::trigger_has_guard(patched, "REPLIC"));
    assert(patched.find("-- comment with BEGIN inside\nDECLARE VARIABLE X INT;\nBEGIN\n  IF (RDB$GET_CONTEXT") != std::string::npos);

    // Routines declared inside the trigger have their own BEGIN, and what they contain does not protect the trigger.
    const std::string routines =
        "AS\nDECLARE FUNCTION LATER (A INT = 1) RETURNS INT;\n"
        "DECLARE FUNCTION F (A INT) RETURNS INT AS DECLARE B INT; BEGIN B = CASE WHEN A > 1 THEN 2 ELSE 3 END; BEGIN END RETURN B; END\n"
        "DECLARE FUNCTION LATER (A INT) RETURNS INT AS BEGIN RETURN F(A); END\n"
        "DECLARE PROCEDURE P AS BEGIN IF (RDB$GET_CONTEXT('USER_SESSION', 'PETRELMESH_ACTIVE') = '1') THEN EXIT; END\n"
        "DECLARE X INT = 1;\n";
    biz.source = routines + "BEGIN X = F(X); END";
    assert(!SchemaAudit::trigger_has_guard(biz.source, "REPLIC"));
    const std::string outside = SchemaAudit::generate_patched_trigger_ddl(biz);
    assert(outside.find(routines + "BEGIN\n  IF (RDB$GET_CONTEXT") != std::string::npos);
    assert(SchemaAudit::trigger_has_guard(outside.substr(outside.find("AS\n")), "REPLIC"));

    assert(SchemaAudit::trigger_has_guard("AS BEGIN IF (CURRENT_USER = 'REPLIC') THEN EXIT; END", "REPLIC"));
    assert(SchemaAudit::trigger_has_guard("AS BEGIN IF ('replic' <> USER) THEN X = 1; END", "REPLIC"));
    assert(!SchemaAudit::trigger_has_guard("AS BEGIN IF (NEW.MODIFIED_USER = 'REPLIC') THEN X = 1; END", "REPLIC"));
    assert(!SchemaAudit::trigger_has_guard("AS BEGIN /* PETRELMESH_ACTIVE */ -- CURRENT_USER = 'REPLIC'\n X = 1; END", "REPLIC"));

    // Those that change the row being written.
    using Names = std::vector<std::string>;
    assert(SchemaAudit::columns_set("AS BEGIN NEW.CHANGED = CURRENT_TIMESTAMP; :new.WHO = USER; END") == (Names{"CHANGED", "WHO"}));
    assert(SchemaAudit::columns_set("AS BEGIN IF (NEW.A = 1 AND NEW.B > 2) THEN X = NEW.C; END").empty()); // it only reads
    assert(SchemaAudit::columns_set("AS BEGIN IF (NEW.ID IS NULL) THEN NEW.ID = GEN_ID(G, 1); END").empty());
    assert(SchemaAudit::columns_set("AS BEGIN NEW.ID = COALESCE(NEW.ID, NEXT VALUE FOR G); END").empty());
    assert(SchemaAudit::columns_set("AS BEGIN IF (1 = 1) THEN new.\"Name\" = 'NEW.B = 1;'; /* ; NEW.C = 1; */ END") == Names{"Name"});
    assert(SchemaAudit::columns_set("AS BEGIN SELECT A, B FROM T WHERE ID = NEW.ID INTO :NEW.X, NEW.Y; END") == (Names{"X", "Y"}));
    assert(SchemaAudit::columns_set("AS BEGIN INSERT INTO LOG VALUES (NEW.ID, NEW.A); END").empty());
    assert(SchemaAudit::columns_set("AS BEGIN NEW.").empty() && SchemaAudit::columns_set("").empty());
    assert(SchemaAudit::updates_table("AS BEGIN UPDATE PRODUCTS SET X = 1 WHERE ID = NEW.ID; END", "PRODUCTS"));
    assert(!SchemaAudit::updates_table("AS BEGIN UPDATE STOCK SET X = 1; END", "PRODUCTS"));
    assert(SchemaAudit::updates_table("AS BEGIN MERGE INTO PRODUCTS P USING S ON P.ID = S.ID WHEN MATCHED THEN UPDATE SET X = 1; END", "PRODUCTS"));
    assert(SchemaAudit::updates_table("AS BEGIN UPDATE OR INSERT INTO PRODUCTS (ID, X) VALUES (NEW.ID, 1); END", "PRODUCTS"));
    assert(!SchemaAudit::updates_table("AS BEGIN MERGE INTO PRODUCTS P USING S ON P.ID = S.ID WHEN NOT MATCHED THEN INSERT (ID) VALUES (1); END", "PRODUCTS"));
    assert(!SchemaAudit::updates_table("AS BEGIN MERGE INTO STOCK S USING PRODUCTS P ON P.ID = S.ID WHEN MATCHED THEN UPDATE SET X = 1; END", "PRODUCTS"));
    assert(SchemaAudit::columns_set("AS BEGIN NEW.A = COALESCE(NEW.A, 1); NEW.A = UPPER(NEW.A); END") == Names{"A"});
    std::cout << "[PASS] test_application_triggers\n";
}

static void test_sql_names() {
    assert(quote_name("ORDER") == "\"ORDER\"");
    assert(quote_name("lower_tbl") == "\"lower_tbl\"");
    assert(quote_name("A\"B") == "\"A\"\"B\"");
    std::cout << "[PASS] test_sql_names\n";
}

// Which tables of a node are captured, and which of their columns.
static void test_tables_of_a_node() {
    std::map<std::string, TableMeta> schema;
    for (const char* name : {"T1", "T2", "SHARED", "LEFT_OUT", "tmp"}) {
        TableMeta t;
        t.name = name;
        t.columns = {column("ID", 8, 4), column("A", 8, 4, true)};
        t.pk_columns = {"ID"};
        t.unique_keys = {{"ID"}};
        schema[name] = t;
    }
    auto rule = [](const char* source, std::vector<std::string> columns, const char* target = "") {
        TableRule r;
        r.source_table = source;
        r.target_table = target;
        r.columns = std::move(columns);
        return r;
    };
    auto link = [](const char* id, const char* source, const char* target) {
        LinkConfig l;
        l.id = id;
        l.source = source;
        l.target = target;
        return l;
    };
    AppConfig cfg;
    cfg.links = {link("L1", "N1", "N2"), link("L2", "N1", "N3"), link("IN", "N4", "N1")};
    cfg.links[0].tables = {rule("T1", {"ID", "A"}), rule("SHARED", {"ID"})};
    cfg.links[1].tables = {rule("shared", {}), rule("X", {"ID"}, "SHARED")};
    cfg.links[2].tables = {rule("ELSEWHERE", {}, "T2")};
    std::map<std::string, CapturedTable> found;
    for (const auto& t : Capture::tables_of(cfg, "N1", schema, 1000)) found[t.name] = t;
    assert(found.size() == 4);
    assert(found.count("T1") && found["T1"].problem.empty());
    assert(found.count("SHARED") && found["SHARED"].columns.empty()); // one link wants them all
    assert(found.count("T2"));        // it only receives it, but its own edits have to be noticed
    assert(found.count("X") && !found["X"].problem.empty());

    cfg.links = {link("ALL", "N1", "N2")};
    cfg.links[0].exclude_tables = {"left_out"};
    assert(Capture::tables_of(cfg, "N1", schema, 1000).size() == 4);
    assert(Capture::tables_of(cfg, "N3", schema, 1000).empty());
    std::cout << "[PASS] test_tables_of_a_node\n";
}

static void test_topological_sort() {
    std::map<std::string, TableMeta> tables;
    TableMeta a; a.name = "A_ROOT";
    a.foreign_keys.push_back({"FK_SELF", "A_ROOT", "A_ROOT", {"PARENT_ID"}, {"ID"}}); // self-FK ignored
    TableMeta b; b.name = "B_CHILD";
    b.foreign_keys.push_back({"FK_B_A", "B_CHILD", "A_ROOT", {"A_ID"}, {"ID"}});
    TableMeta c; c.name = "C_GRANDCHILD";
    c.foreign_keys.push_back({"FK_C_B", "C_GRANDCHILD", "B_CHILD", {"B_ID"}, {"ID"}});
    c.foreign_keys.push_back({"FK_C_A", "C_GRANDCHILD", "A_ROOT", {"A_ID"}, {"ID"}}); // diamond

    tables["C_GRANDCHILD"] = c;
    tables["B_CHILD"] = b;
    tables["A_ROOT"] = a;

    auto order = topological_sort_tables(tables);
    assert(order.size() == 3);
    assert(order[0] == "A_ROOT");
    assert(order[1] == "B_CHILD");
    assert(order[2] == "C_GRANDCHILD");

    // Cycle handling: D <-> E both still emitted cleanly
    std::map<std::string, TableMeta> cyc;
    TableMeta d; d.name = "D"; d.foreign_keys.push_back({"FK1", "D", "E", {"E_ID"}, {"ID"}});
    TableMeta e; e.name = "E"; e.foreign_keys.push_back({"FK2", "E", "D", {"D_ID"}, {"ID"}});
    cyc["D"] = d;
    cyc["E"] = e;
    auto cyc_order = topological_sort_tables(cyc);
    assert(cyc_order.size() == 2);
    std::cout << "[PASS] test_topological_sort\n";
}

static void test_logger_rotation() {
    fs::path tmp = fs::temp_directory_path() / "petrelmesh_log_rot_test";
    std::error_code ec;
    fs::remove_all(tmp, ec);

    Logger::instance().configure(LogLevel::Info, tmp.string(), 1, 3, false);
    Logger::instance().set_max_bytes_for_test(120);
    for (int i = 0; i < 20; ++i) {
        Logger::instance().info("RotTest", "Log rotation verification message number " + std::to_string(i));
    }
    assert(fs::exists(tmp / "petrelmesh.log"));
    assert(fs::exists(tmp / "petrelmesh.log.1"));
    assert(fs::exists(tmp / "petrelmesh.log.2"));
    assert(fs::exists(tmp / "petrelmesh.log.3"));
    assert(!fs::exists(tmp / "petrelmesh.log.4"));

    Logger::instance().configure(LogLevel::Info, "", 10, 2, true);
    fs::remove_all(tmp, ec);
    std::cout << "[PASS] test_logger_rotation\n";
}

static void test_http_fail_closed_auth_token() {
#ifdef _WIN32
    _putenv_s("PETRELMESH_UNSET_TOKEN_UNIT_TEST", "");
#else
    unsetenv("PETRELMESH_UNSET_TOKEN_UNIT_TEST");
#endif
    AppConfig cfg;
    cfg.web.enabled = true;
    cfg.web.host = "127.0.0.1";
    cfg.web.port = 0;
    cfg.web.auth_token = "env:PETRELMESH_UNSET_TOKEN_UNIT_TEST";
    Coordinator coord(cfg);
    HttpServer srv(coord, cfg.web);
    bool threw = false;
    try {
        srv.start();
    } catch (const std::exception&) {
        threw = true;
    }
    assert(threw);
    assert(!srv.is_running());
    std::cout << "[PASS] test_http_fail_closed_auth_token\n";
}

static void test_atomic_save_config_toml() {
    namespace fs = std::filesystem;
    fs::path tmp = fs::temp_directory_path() / "petrelmesh_save_test";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);
    fs::path cfg_path = tmp / "petrelmesh.toml";

    AppConfig cfg;
    cfg.general.instance_name = "AtomicSave1";
    NodeConfig n;
    n.id = "N1";
    n.database = "localhost:C:\\fbdata\\n1.fdb";
    cfg.nodes.push_back(n);

    save_config_toml(cfg, cfg_path.string());
    AppConfig loaded1 = load_config_toml(cfg_path.string());
    assert(loaded1.general.instance_name == "AtomicSave1");

    cfg.general.instance_name = "AtomicSave2";
    save_config_toml(cfg, cfg_path.string());
    AppConfig loaded2 = load_config_toml(cfg_path.string());
    assert(loaded2.general.instance_name == "AtomicSave2");

    int tmp_leftovers = 0;
    for (const auto& entry : fs::directory_iterator(tmp)) {
        if (entry.path().filename().string().find(".tmp.") != std::string::npos) {
            ++tmp_leftovers;
        }
    }
    assert(tmp_leftovers == 0);

    // Concurrent 4-thread saves must never throw, leave temp files, or corrupt TOML
    std::atomic<int> err_count{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t]() {
            try {
                for (int i = 0; i < 8; ++i) {
                    AppConfig c = cfg;
                    c.general.instance_name = "Concurrent_" + std::to_string(t) + "_" + std::to_string(i);
                    save_config_toml(c, cfg_path.string());
                }
            } catch (...) {
                ++err_count;
            }
        });
    }
    for (auto& th : threads) th.join();
    assert(err_count.load() == 0);
    AppConfig loaded_final = load_config_toml(cfg_path.string());
    assert(loaded_final.general.instance_name.rfind("Concurrent_", 0) == 0);
    tmp_leftovers = 0;
    for (const auto& entry : fs::directory_iterator(tmp)) {
        if (entry.path().filename().string().find(".tmp.") != std::string::npos) {
            ++tmp_leftovers;
        }
    }
    assert(tmp_leftovers == 0);

    fs::remove_all(tmp, ec);
    std::cout << "[PASS] test_atomic_save_config_toml\n";
}

static void test_messages() {
    set_language(Language::English);
    assert(tr("Unknown node: {}", "A") == "Unknown node: A");
    assert(localize("Unknown node: A") == "Unknown node: A");

    set_language(Language::Spanish);
    assert(tr("Unknown node: {}", "A") == "Nodo desconocido: A");
    assert(msg("Unknown node: {}", "A") == "Unknown node: A"); // what goes to the log
    assert(localize(msg("Link '{}' references unknown source node '{}'", "L-1", "{}")) == "El enlace 'L-1' usa como origen un nodo que no existe: '{}'");
    assert(localize(msg("Table {} cannot be compared: {}", "T", "it has no primary key")) == "La tabla T no se puede comparar: no tiene clave primaria");
    // The longest pattern is the right one.
    assert(localize("Node A is not prepared to replicate. Run: petrelmesh init-db --node A").ends_with("Ejecute: petrelmesh init-db --node A"));
    assert(localize("violation of FOREIGN KEY constraint") == "violation of FOREIGN KEY constraint");
    assert(localize("").empty());
    {
        const LanguageScope other(Language::English);
        assert(tr("Unknown node: {}", "A") == "Unknown node: A");
    }
    assert(current_language() == Language::Spanish);

    // Each message finds its own translation, also when it is already written.
    for (const auto& m : all_messages()) {
        std::vector<std::string> values;
        for (size_t at = m.english.find("{}"); at != std::string_view::npos; at = m.english.find("{}", at + 2)) {
            values.push_back("v" + std::to_string(values.size()));
        }
        const std::string expected = fill_message(m.spanish, values), found = localize(fill_message(m.english, values));
        if (found != expected) std::cerr << "got: " << found << "\nexpected: " << expected << "\n";
        assert(found == expected);
    }

    const fs::path file = fs::temp_directory_path() / "petrelmesh_language.toml";
    for (const auto& [line, lang] : {std::pair{"language = \"en\"", Language::English}, std::pair{"  language=\"es\" # comment", Language::Spanish}}) {
        std::ofstream(file) << "[web]\n" << line << "\nbroken [[[\n";
        assert(language_of_config(file.string()) == lang);
    }
    fs::remove(file);
    set_language(Language::English);
    std::cout << "[PASS] test_messages\n";
}

int main() {
    std::cout << std::unitbuf;
    test_json();
    test_messages();
    test_fit_text_or_throw();
    test_toml_config();
    test_atomic_save_config_toml();
    test_row_keys();
    test_sql_names();
    test_application_triggers();
    test_tables_of_a_node();
    test_topological_sort();
    test_logger_rotation();
    test_http_fail_closed_auth_token();
    std::cout << "All unit tests passed!\n";
    return 0;
}
