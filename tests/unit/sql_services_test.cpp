// Copyright 2026 Ralph Montague
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// SV1 (docs/reeve-services-design.md, 2): services in the catalog, foreign servers of
// the wrapper hrpc and user mappings. The laws: a random walk of the statements leaves
// what a plain model of them says, error for error, through savepoints and reopens; an
// address, a time and a file's name are read as written down here; who may do what is
// PostgreSQL's, and naming a certificate needs pg_read_server_files besides.

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <format>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;

namespace {

Database open_db()
{
    auto db = Database::open();
    REQUIRE(db);
    return std::move(*db);
}

Database open_file(const std::filesystem::path& path, StoreKind kind)
{
    auto db = Database::open(path.string(), kind);
    if (!db) FAIL(to_string(db.error()));
    return std::move(*db);
}

void exec(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    if (!r) FAIL(std::string(text) + ": " + to_string(r.error()));
}

// The rows, a column's values between '|', a row a line.
std::string rows_of(Database& db, std::string_view text)
{
    auto st = db.prepare(text);
    if (!st) return "ERROR " + sqlstate(st.error()) + " " + sql_message(st.error());
    std::string r;
    while (true) {
        auto more = st->step();
        if (!more) return "ERROR " + sqlstate(more.error()) + " " + sql_message(more.error());
        if (!*more) return r;
        if (!r.empty()) r += '\n';
        for (size_t i = 0; i < st->column_count(); i++) r += (i ? "|" : "") + format(st->column(i)).value_or("NULL");
    }
}

std::string state_of(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    return r ? std::string("00000") : sqlstate(r.error());
}

struct Said {
    std::string state, message, detail, hint;
};
Said said(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    if (r) return {"00000", {}, {}, {}};
    return {sqlstate(r.error()), sql_message(r.error()), sql_detail(r.error()), sql_hint(r.error())};
}

struct TempFile {
    std::filesystem::path path;
    explicit TempFile(std::string_view tag)
    {
        const char* dir = std::getenv("TMPDIR");
        path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-services-{}-{}.db", tag, ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    ~TempFile()
    {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

const std::string Good = "OPTIONS (interface 'acme.Mailer', address 'quic://mail.internal:4433')";

std::string create(const std::string& name, const std::string& options = Good)
{
    return "CREATE SERVER " + name + " FOREIGN DATA WRAPPER hrpc " + options;
}

}

TEST_CASE("sql services: a server and its mappings as the relations have them", "[sql][services]")
{
    auto db = open_db();
    CHECK(rows_of(db, "SELECT fdwname, fdwacl IS NULL, fdwhandler, fdwoptions IS NULL FROM pg_foreign_data_wrapper") == "hrpc|t|0|t");
    CHECK(rows_of(db, "SELECT count(*) FROM pg_foreign_server") == "0");
    exec(db, "CREATE ROLE shop_owner; CREATE ROLE clerk");
    exec(db, "CREATE SERVER mail TYPE 'letters' VERSION '2' FOREIGN DATA WRAPPER hrpc "
             "OPTIONS (interface 'acme.Mailer', address 'quic://mail.internal:4433', timeout '30 s')");
    exec(db, "CREATE USER MAPPING FOR shop_owner SERVER mail OPTIONS (certificate 'shop')");
    exec(db, "CREATE USER MAPPING FOR PUBLIC SERVER mail");
    exec(db, "CREATE USER MAPPING FOR CURRENT_USER SERVER mail OPTIONS (certificate 'root')");
    CHECK(rows_of(db, "SELECT srvname, srvtype, srvversion, srvoptions, srvacl IS NULL FROM pg_foreign_server")
          == "mail|letters|2|{interface=acme.Mailer,address=quic://mail.internal:4433,\"timeout=30 s\"}|t");
    CHECK(rows_of(db, "SELECT o.option_name, o.option_value FROM pg_foreign_server, pg_options_to_table(srvoptions) o ORDER BY 1")
          == "address|quic://mail.internal:4433\ninterface|acme.Mailer\ntimeout|30 s");
    CHECK(rows_of(db, "SELECT srvname, umuser = 0, usename <> 'public', umoptions FROM pg_user_mappings ORDER BY umoptions NULLS LAST")
          == "mail|f|t|{certificate=root}\nmail|f|t|{certificate=shop}\nmail|t|f|NULL");
    CHECK(rows_of(db, "SELECT count(*) FROM pg_user_mapping m JOIN pg_foreign_server s ON s.oid = m.umserver JOIN pg_foreign_data_wrapper w ON w.oid = s.srvfdw") == "3");
    CHECK(rows_of(db, "SELECT relname FROM pg_class WHERE oid IN (1417, 1418, 2328) ORDER BY 1") == "pg_foreign_data_wrapper\npg_foreign_server\npg_user_mapping");

    // ALTER: ADD, SET, DROP, VERSION; the names, the comments.
    exec(db, "ALTER SERVER mail VERSION '3' OPTIONS (SET timeout '1 min', ADD ca 'own-ca', SET address 'h2://[fe80::1]:443')");
    CHECK(rows_of(db, "SELECT srvversion, srvoptions FROM pg_foreign_server")
          == "3|{interface=acme.Mailer,address=h2://[fe80::1]:443,\"timeout=1 min\",ca=own-ca}");
    exec(db, "ALTER SERVER mail OPTIONS (DROP timeout, DROP ca)");
    exec(db, "ALTER SERVER mail VERSION NULL");
    exec(db, "ALTER SERVER mail RENAME TO \"Post\"");
    CHECK(rows_of(db, "SELECT srvname, srvversion, srvoptions FROM pg_foreign_server") == "Post|NULL|{interface=acme.Mailer,address=h2://[fe80::1]:443}");
    CHECK(rows_of(db, "SELECT DISTINCT srvname FROM pg_user_mappings") == "Post");
    exec(db, "COMMENT ON SERVER \"Post\" IS 'sends letters'; COMMENT ON FOREIGN DATA WRAPPER hrpc IS 'ours'");
    CHECK(rows_of(db, "SELECT obj_description(oid, 'pg_foreign_server') FROM pg_foreign_server") == "sends letters");
    CHECK(rows_of(db, "SELECT oid, obj_description(oid, 'pg_foreign_data_wrapper') FROM pg_foreign_data_wrapper") == "13619|ours");
    exec(db, "ALTER USER MAPPING FOR shop_owner SERVER \"Post\" OPTIONS (SET certificate 'shop2')");
    CHECK(rows_of(db, "SELECT umoptions FROM pg_user_mappings WHERE usename = 'shop_owner'") == "{certificate=shop2}");

    // Dropped with what stands on it, or not at all.
    auto s = said(db, "DROP SERVER \"Post\"");
    CHECK(s.state == "2BP01");
    CHECK(s.message == "cannot drop server Post because other objects depend on it");
    CHECK(s.detail.contains("user mapping for shop_owner on server Post depends on server Post"));
    CHECK(s.detail.contains("user mapping for public on server Post depends on server Post"));
    exec(db, "DROP SERVER \"Post\" CASCADE");
    CHECK(rows_of(db, "SELECT (SELECT count(*) FROM pg_foreign_server), (SELECT count(*) FROM pg_user_mappings)") == "0|0");
    CHECK(rows_of(db, "SELECT count(*) FROM pg_description WHERE classoid = 1417") == "0");
    // The words are names still.
    exec(db, "CREATE TABLE server (options int, wrapper int, mapping text); INSERT INTO server VALUES (1, 2, 'x')");
    CHECK(rows_of(db, "SELECT options, wrapper server, mapping options FROM server AS options") == "1|2|x");
}

TEST_CASE("sql services: what an option says", "[sql][services]")
{
    auto db = open_db();
    const auto with = [](const std::string& option, const std::string& value) {
        std::string o = "OPTIONS (";
        if (option != "interface") o += "interface 'a.B', ";
        if (option != "address") o += "address 'tcp://h:1', ";
        return create("s", o + option + " '" + value + "')");
    };
    const auto good = [&](const std::string& option, const std::string& value) {
        INFO(option << " = " << value);
        CHECK(state_of(db, with(option, value)) == "00000");
        exec(db, "DROP SERVER IF EXISTS s");
    };
    const auto bad = [&](const std::string& option, const std::string& value, const std::string& message) {
        INFO(option << " = " << value);
        const auto s = said(db, with(option, value));
        CHECK(s.state == "HV024");
        CHECK(s.message.contains(message));
        CHECK(!s.hint.empty());
        exec(db, "DROP SERVER IF EXISTS s");
    };
    for (const char* a: {"tcp://localhost:1", "h2c://10.0.0.1:65535", "h2://a-b.example.com:443", "h3://my_host:4433", "quic://[::1]:4433", "tcp://[::ffff:1.2.3.4]:80"}) {
        good("address", a);
    }
    bad("address", "", "has no scheme");
    bad("address", "mail.internal:4433", "has no scheme");
    bad("address", "http://h:80", "unknown scheme \"http\"");
    bad("address", "QUIC://h:80", "unknown scheme \"QUIC\"");
    bad("address", "://h:80", "unknown scheme \"\"");
    bad("address", "tcp://h", "has no port");
    bad("address", "tcp://h:", "has no port");
    bad("address", "tcp://:80", "has no host");
    bad("address", "tcp://", "has no host");
    bad("address", "tcp://h:0", "where its port is to be");
    bad("address", "tcp://h:65536", "where its port is to be");
    bad("address", "tcp://h:99999999999999999999", "where its port is to be");
    bad("address", "tcp://h:80/path", "where its port is to be");
    bad("address", "tcp://h:+80", "where its port is to be");
    bad("address", "tcp://me@h:80", "that is none");
    bad("address", "tcp://h/x:80", "that is none");
    bad("address", "tcp://::1:80", "has no host");
    bad("address", "tcp://fe80::1:80", "where its port is to be");
    bad("address", "tcp://[::1:80", "without its \"]\"");
    bad("address", "tcp://[::1]", "has no port");
    bad("address", "tcp://[h]:80", "IPv6");
    bad("address", "tcp://[]:80", "IPv6");
    for (const char* t: {"1ms", "30 s", "1.5 min", "24 d", " 2 h ", "0.001 s"}) good("timeout", t);
    bad("timeout", "", "is no time");
    bad("timeout", "30", "has no unit");
    bad("timeout", "30 sec", "unknown unit \"sec\"");
    bad("timeout", "0 s", "not above zero");
    bad("timeout", "-1 s", "not above zero");
    bad("timeout", "0.4 ms", "not above zero");
    bad("timeout", "25 d", "longer than 24 days");
    bad("timeout", "inf s", "is no time");
    bad("timeout", "nan s", "is no time");
    bad("timeout", "1e3 s", "unknown unit");
    good("ca", "Own_CA-1.b");
    for (const char* f: {"", ".", "..", "../x", "a/b", ".hidden", "a b", "a\\b", "ключ"}) bad("ca", f, "cannot be the name of a file");
    good("interface", "my-db.module");
    bad("interface", "", "no name of an interface");
    bad("interface", "a b", "no name of an interface");

    const auto one = [&](const std::string& text, const std::string& state, const std::string& message) {
        INFO(text);
        const auto s = said(db, text);
        CHECK(s.state == state);
        CHECK(s.message == message);
        exec(db, "DROP SERVER IF EXISTS s CASCADE");
    };
    one(create("s", ""), "HV002", "a service needs the option \"interface\"");
    one(create("s", "OPTIONS (interface 'a.B')"), "HV002", "a service needs the option \"address\"");
    one(create("s", "OPTIONS (interface 'a.B', address 'tcp://h:1', host 'x')"), "HV00D", "invalid option \"host\"");
    one(create("s", "OPTIONS (interface 'a.B', interface 'a.C', address 'tcp://h:1')"), "42710", "option \"interface\" provided more than once");
    CHECK(said(db, create("s", "OPTIONS (host 'x')")).hint == "A server of the wrapper hrpc has the options interface, address, timeout and ca.");
    exec(db, create("s"));
    one("ALTER SERVER s OPTIONS (DROP address)", "HV002", "a service needs the option \"address\"");
    exec(db, create("s"));
    one("ALTER SERVER s OPTIONS (ADD address 'tcp://h:1')", "42710", "option \"address\" provided more than once");
    exec(db, create("s"));
    one("ALTER SERVER s OPTIONS (SET timeout '1 s')", "42704", "option \"timeout\" not found");
    exec(db, create("s"));
    one("ALTER SERVER s OPTIONS (DROP timeout)", "42704", "option \"timeout\" not found");
    exec(db, create("s"));
    one("CREATE USER MAPPING FOR CURRENT_USER SERVER s OPTIONS (password 'x')", "HV00D", "invalid option \"password\"");
    exec(db, create("s"));
    one("CREATE USER MAPPING FOR CURRENT_USER SERVER s OPTIONS (user '')", "HV024", "\"\" cannot be the name of a user");
    exec(db, create("s"));
    one("CREATE USER MAPPING FOR CURRENT_USER SERVER s OPTIONS (certificate '../shop')", "HV024", "\"../shop\" cannot be the name of a file with a certificate and its key");
    one("CREATE SERVER s FOREIGN DATA WRAPPER postgres_fdw OPTIONS (host 'h')", "42704", "foreign-data wrapper \"postgres_fdw\" does not exist");
}

TEST_CASE("sql services: what there is instead of foreign tables", "[sql][services]")
{
    auto db = open_db();
    for (const auto& [text, message, at]: std::vector<std::tuple<std::string, std::string, int>>{
             {"CREATE FOREIGN TABLE t (a int) SERVER s", "there are no foreign tables here", 8},
             {"DROP FOREIGN TABLE t", "there are no foreign tables here", 6},
             {"ALTER FOREIGN TABLE t ADD COLUMN b int", "there are no foreign tables here", 7},
             {"CREATE FOREIGN DATA WRAPPER w", "there are no foreign-data wrappers of one's own here", 8},
             {"DROP FOREIGN DATA WRAPPER hrpc", "there are no foreign-data wrappers of one's own here", 6},
             {"IMPORT FOREIGN SCHEMA a FROM SERVER s INTO b", "there are no foreign schemas to import here", 1}}) {
        INFO(text);
        auto r = db.exec(text);
        REQUIRE(!r);
        CHECK(sqlstate(r.error()) == "0A000");
        CHECK(sql_message(r.error()) == message);
        CHECK(sql_hint(r.error()).contains("CREATE SERVER"));
        CHECK(sql_position(r.error()) == at);
    }
    CHECK(state_of(db, "CREATE TABLE t (a int, FOREIGN)") == "42601");
    CHECK(state_of(db, "CREATE FOREIGN") == "42601");
    CHECK(state_of(db, "CREATE EXTENSION hrpc") == "42710");
    CHECK(said(db, "DROP EXTENSION hrpc").message == "cannot drop extension hrpc: it is built into the engine");
    CHECK(rows_of(db, "SELECT extname FROM pg_extension ORDER BY 1") == "hrpc\nplpgsql");
    CHECK(rows_of(db, "SELECT e.extname FROM pg_depend d JOIN pg_extension e ON e.oid = d.refobjid JOIN pg_foreign_data_wrapper w ON w.oid = d.objid WHERE deptype = 'e'") == "hrpc");
}

TEST_CASE("sql services: who may do what", "[sql][services]")
{
    auto db = open_db();
    exec(db, "CREATE ROLE maker; CREATE ROLE user1; CREATE ROLE user2; CREATE ROLE keys; GRANT pg_read_server_files TO keys");
    const auto as = [&](const std::string& role, const std::string& text) {
        exec(db, "SET ROLE " + role);
        auto s = said(db, text);
        exec(db, "RESET ROLE");
        return s;
    };
    const auto denied = [&](const std::string& role, const std::string& text, const std::string& message) {
        INFO(role << ": " << text);
        const auto s = as(role, text);
        CHECK(s.state == "42501");
        CHECK(s.message == message);
    };
    const auto may = [&](const std::string& role, const std::string& text) {
        INFO(role << ": " << text);
        const auto s = as(role, text);
        CHECK(s.state + s.message == "00000");
    };
    // A server is made by who may use the wrapper.
    denied("maker", create("mail"), "permission denied for foreign-data wrapper hrpc");
    denied("maker", "GRANT USAGE ON FOREIGN DATA WRAPPER hrpc TO user1", "permission denied for foreign-data wrapper hrpc");
    CHECK(rows_of(db, "SELECT has_foreign_data_wrapper_privilege('maker', 'hrpc', 'USAGE'), has_foreign_data_wrapper_privilege('hrpc', 'USAGE')") == "f|t");
    exec(db, "GRANT USAGE ON FOREIGN DATA WRAPPER hrpc TO maker");
    CHECK(rows_of(db, "SELECT has_foreign_data_wrapper_privilege('maker', 'hrpc', 'USAGE'), has_foreign_data_wrapper_privilege('maker', 13619, 'USAGE')") == "t|t");
    CHECK(rows_of(db, "SELECT fdwacl::text LIKE '%maker=U/%' FROM pg_foreign_data_wrapper") == "t");
    may("maker", create("mail"));
    CHECK(rows_of(db, "SELECT pg_get_userbyid(srvowner) FROM pg_foreign_server") == "maker");
    // It is its owner's.
    for (const std::string t: {"ALTER SERVER mail VERSION '1'", "ALTER SERVER mail RENAME TO x", "DROP SERVER mail", "COMMENT ON SERVER mail IS 'x'",
                               "ALTER SERVER mail OWNER TO user1", "CREATE USER MAPPING FOR PUBLIC SERVER mail", "CREATE USER MAPPING FOR user2 SERVER mail"}) {
        denied("user1", t, "must be owner of foreign server mail");
    }
    // A role maps itself when it may use the server.
    denied("user1", "CREATE USER MAPPING FOR user1 SERVER mail", "permission denied for foreign server mail");
    CHECK(rows_of(db, "SELECT has_server_privilege('user1', 'mail', 'USAGE'), has_server_privilege('maker', 'mail', 'USAGE WITH GRANT OPTION')") == "f|t");
    may("maker", "GRANT USAGE ON FOREIGN SERVER mail TO user1 WITH GRANT OPTION");
    may("user1", "GRANT USAGE ON FOREIGN SERVER mail TO user2");
    CHECK(rows_of(db, "SELECT has_server_privilege('user1', 'mail', 'USAGE'), has_server_privilege('user2', oid, 'USAGE'), srvacl FROM pg_foreign_server")
          == "t|t|{maker=U/maker,user1=U*/maker,user2=U/user1}");
    may("user1", "CREATE USER MAPPING FOR user1 SERVER mail");
    may("user2", "CREATE USER MAPPING IF NOT EXISTS FOR USER SERVER mail");
    // Who names a certificate acts with its key.
    denied("user1", "ALTER USER MAPPING FOR user1 SERVER mail OPTIONS (ADD certificate 'admin')", "permission denied to name a certificate");
    denied("maker", "CREATE USER MAPPING FOR PUBLIC SERVER mail OPTIONS (certificate 'admin')", "permission denied to name a certificate");
    may("maker", "GRANT USAGE ON FOREIGN SERVER mail TO keys");
    may("keys", "CREATE USER MAPPING FOR CURRENT_ROLE SERVER mail OPTIONS (certificate 'k')");
    exec(db, "ALTER USER MAPPING FOR user1 SERVER mail OPTIONS (ADD certificate 'one')");
    denied("user1", "ALTER USER MAPPING FOR user1 SERVER mail OPTIONS (SET certificate 'admin')", "permission denied to name a certificate");
    // A mapping's options are seen by whom they concern; the table is a superuser's.
    const std::string seen = "SELECT usename, umoptions FROM pg_user_mappings ORDER BY 1";
    CHECK(rows_of(db, seen) == "keys|{certificate=k}\nuser1|{certificate=one}\nuser2|NULL");
    exec(db, "SET ROLE user1");
    CHECK(rows_of(db, seen) == "keys|NULL\nuser1|{certificate=one}\nuser2|NULL");
    CHECK(rows_of(db, "SELECT count(*) FROM pg_user_mapping") == "ERROR 42501 permission denied for table pg_user_mapping");
    CHECK(rows_of(db, "SELECT count(*) FROM pg_authid") == "ERROR 42501 permission denied for table pg_authid");
    CHECK(rows_of(db, "SELECT has_table_privilege('pg_authid', 'SELECT'), has_table_privilege('pg_roles', 'SELECT')") == "f|t");
    exec(db, "RESET ROLE");
    // What the superuser's view reads, its readers may.
    exec(db, "CREATE VIEW names AS SELECT rolname FROM pg_authid WHERE rolname = 'user1'; GRANT SELECT ON names TO user1");
    exec(db, "SET ROLE user1");
    CHECK(rows_of(db, "SELECT * FROM names") == "user1");
    exec(db, "RESET ROLE");
    may("user1", "ALTER USER MAPPING FOR user1 SERVER mail OPTIONS (DROP certificate)");
    may("user1", "DROP USER MAPPING FOR user1 SERVER mail");
    // Rights go as they do elsewhere.
    CHECK(as("maker", "REVOKE USAGE ON FOREIGN SERVER mail FROM user1").state == "2BP01");
    may("maker", "REVOKE USAGE ON FOREIGN SERVER mail FROM user1 CASCADE");
    CHECK(rows_of(db, "SELECT has_server_privilege('user2', 'mail', 'USAGE')") == "f");
    CHECK(said(db, "GRANT SELECT ON FOREIGN SERVER mail TO user1").message == "invalid privilege type SELECT for foreign server");
    CHECK(said(db, "GRANT SELECT ON FOREIGN DATA WRAPPER hrpc TO user1").message == "invalid privilege type SELECT for foreign-data wrapper");
    CHECK(said(db, "GRANT USAGE ON FOREIGN SERVER nope TO user1").message == "server \"nope\" does not exist");
    CHECK(said(db, "GRANT USAGE ON FOREIGN DATA WRAPPER nope TO user1").state == "42704");
    CHECK(rows_of(db, "SELECT has_server_privilege('nope', 'USAGE')") == "ERROR 42704 server \"nope\" does not exist");
    CHECK(rows_of(db, "SELECT has_server_privilege(1::oid, 'USAGE') IS NULL") == "t");
    // A new owner is one who could have made it.
    exec(db, "GRANT user1 TO maker");
    denied("maker", "ALTER SERVER mail OWNER TO user1", "permission denied for foreign-data wrapper hrpc");
    exec(db, "GRANT USAGE ON FOREIGN DATA WRAPPER hrpc TO user1");
    may("maker", "ALTER SERVER mail OWNER TO user1");
    CHECK(rows_of(db, "SELECT pg_get_userbyid(srvowner) FROM pg_foreign_server") == "user1");
}

TEST_CASE("sql services: roles go, and what they had", "[sql][services]")
{
    auto db = open_db();
    exec(db, "CREATE ROLE a; CREATE ROLE b; CREATE ROLE c");
    exec(db, "GRANT USAGE ON FOREIGN DATA WRAPPER hrpc TO a, b");
    exec(db, "SET ROLE a; " + create("one") + "; RESET ROLE; " + create("two"));
    exec(db, "CREATE USER MAPPING FOR b SERVER two; CREATE USER MAPPING FOR c SERVER one");
    auto s = said(db, "DROP ROLE a");
    CHECK(s.state == "2BP01");
    CHECK(s.detail.contains("owner of server one"));
    CHECK(s.detail.contains("privileges for foreign-data wrapper hrpc"));
    s = said(db, "DROP ROLE b");
    CHECK(s.detail.contains("owner of user mapping for b on server two"));
    // Its servers go to another; its mappings are its own.
    exec(db, "CREATE USER MAPPING FOR a SERVER two");
    exec(db, "REASSIGN OWNED BY a TO b");
    CHECK(rows_of(db, "SELECT srvname, pg_get_userbyid(srvowner) = 'b' FROM pg_foreign_server ORDER BY 1") == "one|t\ntwo|f");
    CHECK(rows_of(db, "SELECT usename, srvname FROM pg_user_mappings ORDER BY 1") == "a|two\nb|two\nc|one");
    exec(db, "DROP OWNED BY a");
    exec(db, "DROP ROLE a");
    CHECK(rows_of(db, "SELECT usename, srvname FROM pg_user_mappings ORDER BY 1") == "b|two\nc|one");
    CHECK(state_of(db, "DROP OWNED BY b") == "2BP01");   // c's mapping is on its server
    exec(db, "DROP OWNED BY b CASCADE");
    exec(db, "DROP ROLE b; DROP ROLE c");
    CHECK(rows_of(db, "SELECT srvname FROM pg_foreign_server") == "two");
    CHECK(rows_of(db, "SELECT count(*) FROM pg_user_mappings") == "0");
    // Default privileges of schemas are none of a server's.
    exec(db, "CREATE ROLE d; ALTER DEFAULT PRIVILEGES GRANT USAGE ON SCHEMAS TO d");
    exec(db, create("three"));
    CHECK(rows_of(db, "SELECT srvacl IS NULL FROM pg_foreign_server WHERE srvname = 'three'") == "t");
}

// The model: servers by name (their options in order, the label), the mappings.
namespace {
struct Model {
    using Options = std::vector<std::pair<std::string, std::string>>;
    struct Server {
        std::optional<std::string> version;
        Options options;
        std::map<std::string, Options> mappings;   // by the role
        std::string comment;
        bool operator==(const Server&) const = default;
    };
    std::map<std::string, Server> servers;
    bool operator==(const Model&) const = default;

    static std::string text(const Options& o)
    {
        std::string r;
        for (const auto& [n, v]: o) r += (r.empty() ? "" : ";") + n + "=" + v;
        return r;
    }
    std::string shown() const
    {
        std::string r;
        for (const auto& [n, s]: servers) {
            r += std::format("{}|{}|{}|{}\n", n, s.version.value_or("NULL"), text(s.options), s.comment.empty() ? "NULL" : s.comment);
            for (const auto& [role, o]: s.mappings) r += std::format("  {}|{}\n", role, text(o));
        }
        return r;
    }
};

std::string shown(Database& db)
{
    std::string r;
    size_t at = 0;
    const auto servers = rows_of(db, "SELECT srvname, srvversion, array_to_string(srvoptions, ';'), obj_description(oid, 'pg_foreign_server') "
                                     "FROM pg_foreign_server ORDER BY srvname COLLATE \"C\"");
    while (at < servers.size()) {
        const auto nl = std::min(servers.find('\n', at), servers.size());
        const auto line = servers.substr(at, nl - at);
        at = nl + 1;
        r += line + "\n";
        const auto ms = rows_of(db, "SELECT usename, coalesce(array_to_string(umoptions, ';'), '') FROM pg_user_mappings WHERE srvname = '"
                                        + line.substr(0, line.find('|')) + "' ORDER BY usename COLLATE \"C\"");
        for (size_t i = 0; i < ms.size();) {
            const auto e = std::min(ms.find('\n', i), ms.size());
            r += "  " + ms.substr(i, e - i) + "\n";
            i = e + 1;
        }
    }
    return r;
}
}

TEST_CASE("sql services: a random walk is its model's, through savepoints and reopens", "[sql][services]")
{
    for (const auto kind: {StoreKind::memory, StoreKind::oltp, StoreKind::swmr}) {
        const bool file = kind != StoreKind::memory;
        for (uint32_t seed = 1; seed <= (file ? 3u : 12u); seed++) {
            INFO("store " << int(kind) << ", seed " << seed);
            std::mt19937 rng(seed);
            const auto pick = [&](uint32_t n) { return rng() % n; };
            TempFile f(std::format("walk{}", seed));
            auto db = file ? open_file(f.path, kind) : open_db();
            exec(db, "CREATE ROLE ra; CREATE ROLE rb");
            const std::vector<std::string> names{"s1", "s2", "s3"}, roles{"ra", "rb", "public"};
            Model m;
            std::vector<Model> saved;   // the savepoints of an open transaction
            bool in_txn = false;
            for (int step = 0; step < 220; step++) {
                const auto name = names[pick(3)], role = roles[pick(3)];
                const bool there = m.servers.contains(name);
                Model next = m;
                std::string sql, want = "00000";
                switch (pick(in_txn ? 11 : 10)) {
                    case 0: case 1: {
                        const bool ine = pick(4) == 0;
                        Model::Options o{{"interface", std::format("i.F{}", pick(9))}, {"address", std::format("tcp://h{}:{}", pick(9), 1 + pick(9))}};
                        if (pick(2)) o.insert(o.begin() + pick(3), {"timeout", std::format("{} s", 1 + pick(9))});
                        std::string opts;
                        for (const auto& [n, v]: o) opts += (opts.empty() ? "" : ", ") + n + " '" + v + "'";
                        const bool version = pick(2);
                        sql = std::format("CREATE SERVER {}{}{} FOREIGN DATA WRAPPER hrpc OPTIONS ({})", ine ? "IF NOT EXISTS " : "", name, version ? " VERSION 'v1'" : "", opts);
                        if (!there) next.servers[name] = {version ? std::optional<std::string>("v1") : std::nullopt, o, {}, {}};
                        else if (!ine) want = "42710";
                        break;
                    }
                    case 2: case 3: {   // ALTER: up to three changes, one that fails fails all
                        const std::vector<std::string> opts{"timeout", "ca", "address"};
                        std::string list;
                        for (uint32_t i = 0, n = 1 + pick(3); i < n; i++) {
                            const auto o = opts[pick(3)];
                            const auto v = o == "timeout" ? std::format("{} min", 1 + pick(9)) : o == "ca" ? std::format("ca{}", pick(9)) : std::format("h3://x{}:9", pick(9));
                            const auto how = pick(3);
                            list += (i ? ", " : "") + (how == 0 ? "ADD " + o + " '" + v + "'" : how == 1 ? "SET " + o + " '" + v + "'" : "DROP " + o);
                            if (!there || want != "00000") continue;
                            auto& os = next.servers[name].options;
                            auto it = std::ranges::find(os, o, &std::pair<std::string, std::string>::first);
                            if (how == 0) {
                                if (it != os.end()) want = "42710";
                                else os.emplace_back(o, v);
                            }
                            else if (it == os.end()) want = "42704";
                            else if (how == 1) it->second = v;
                            else os.erase(it);
                        }
                        const bool version = pick(3) == 0;
                        sql = std::format("ALTER SERVER {}{} OPTIONS ({})", name, version ? " VERSION 'v2'" : "", list);
                        if (!there) want = "42704";
                        else if (want == "00000") {
                            auto& s = next.servers[name];
                            if (std::ranges::find(s.options, std::string("address"), &std::pair<std::string, std::string>::first) == s.options.end()) want = "HV002";
                            if (version) s.version = "v2";
                        }
                        break;
                    }
                    case 4: {
                        const auto to = names[pick(3)];
                        sql = std::format("ALTER SERVER {} RENAME TO {}", name, to);
                        if (!there) want = "42704";
                        else if (m.servers.contains(to)) want = "42710";
                        else {
                            auto node = next.servers.extract(name);
                            node.key() = to;
                            next.servers.insert(std::move(node));
                        }
                        break;
                    }
                    case 5: {
                        const bool cascade = pick(2), ie = pick(2);
                        sql = std::format("DROP SERVER {}{}{}", ie ? "IF EXISTS " : "", name, cascade ? " CASCADE" : "");
                        if (!there) want = ie ? "00000" : "42704";
                        else if (!cascade && !m.servers[name].mappings.empty()) want = "2BP01";
                        else next.servers.erase(name);
                        break;
                    }
                    case 6: case 7: {
                        const bool cert = pick(2);
                        sql = std::format("CREATE USER MAPPING FOR {} SERVER {}{}", role, name, cert ? " OPTIONS (certificate 'k1')" : "");
                        if (!there) want = "42704";
                        else if (m.servers[name].mappings.contains(role)) want = "42710";
                        else next.servers[name].mappings[role] = cert ? Model::Options{{"certificate", "k1"}} : Model::Options{};
                        break;
                    }
                    case 8: {
                        const bool drop = pick(2);
                        sql = drop ? std::format("DROP USER MAPPING FOR {} SERVER {}", role, name)
                                   : std::format("ALTER USER MAPPING FOR {} SERVER {} OPTIONS (SET certificate 'k{}')", role, name, 2 + pick(5));
                        if (!there || !m.servers[name].mappings.contains(role)) want = "42704";
                        else if (drop) next.servers[name].mappings.erase(role);
                        else if (m.servers[name].mappings[role].empty()) want = "42704";
                        else next.servers[name].mappings[role][0].second = sql.substr(sql.find("'") + 1, 2);
                        break;
                    }
                    case 9: {
                        sql = std::format("COMMENT ON SERVER {} IS 'c{}'", name, step);
                        if (!there) want = "42704";
                        else next.servers[name].comment = std::format("c{}", step);
                        break;
                    }
                    case 10: {   // the transaction's end, or back to its savepoint
                        const bool undo = pick(2);
                        exec(db, undo ? "ROLLBACK" : "COMMIT");
                        if (undo) m = saved.front();
                        saved.clear();
                        in_txn = false;
                        CHECK(shown(db) == m.shown());
                        continue;
                    }
                }
                if (!in_txn && pick(12) == 0) {
                    exec(db, "BEGIN");
                    in_txn = true;
                    saved = {m};
                }
                if (in_txn) exec(db, "SAVEPOINT p");
                const auto got = state_of(db, sql);
                if (got != want) FAIL(sql + ": " + got + ", the model " + want + "\n" + m.shown());
                if (got == "00000") m = std::move(next);
                if (in_txn) {
                    // A savepoint is gone back to after an error, and now and then without one.
                    if (got != "00000") exec(db, "ROLLBACK TO p");
                }
                if (step % 10 == 0 || got != "00000") {
                    const auto now = shown(db);
                    if (now != m.shown()) FAIL(sql + "\nis\n" + now + "the model\n" + m.shown());
                }
                if (file && !in_txn && pick(25) == 0) {
                    db = open_db();   // the file's is closed before it is opened anew
                    db = open_file(f.path, kind);
                    CHECK(shown(db) == m.shown());
                }
            }
        }
    }
}

// A module may be before its services: its definition says so, the program's relation tells which.
TEST_CASE("sql services: a module that uses a service", "[sql][services][reeve]")
{
    auto db = open_db();
    const std::string make = "CREATE OR REPLACE MODULE AS $reeve$module m; use service mail; use service acme.bank as bank;\n"
                             "pub task go() { let r = mail.send(@{to: \"a\"});\n bank.pay(@{n: 1}); }$reeve$";
    const auto notices = [&] {
        auto st = db.prepare(make);
        REQUIRE(st);
        auto r = st->step();
        if (!r) FAIL(to_string(r.error()));
        std::string s;
        for (const auto& n: st->notices()) s += n.message + "\n";
        return s;
    };
    CHECK(notices() == "there is no service \"mail\" yet: calls of it fail until CREATE SERVER mail FOREIGN DATA WRAPPER hrpc makes it\n"
                       "there is no service \"acme.bank\" yet: calls of it fail until CREATE SERVER \"acme.bank\" FOREIGN DATA WRAPPER hrpc makes it\n");
    exec(db, create("mail"));
    CHECK(notices().starts_with("there is no service \"acme.bank\" yet"));
    CHECK(rows_of(db, "SELECT function, line, callee_module, callee, kind, problem FROM reeve_calls ORDER BY line")
          == "go|2|mail|send|service|NULL\ngo|3|acme.bank|pay|service|there is no service `acme.bank`: CREATE SERVER .. FOREIGN DATA WRAPPER hrpc makes one");
    exec(db, create("\"acme.bank\""));
    CHECK(notices().empty());
    CHECK(rows_of(db, "SELECT count(problem) FROM reeve_calls") == "0");
}
