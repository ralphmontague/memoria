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

// G16 (docs/sql-pg-gaps-design.md): row-level security. The laws: the rows a
// role sees are those the policies' model admits (the permissive OR-ed, the
// restrictive AND-ed, none permissive: none); a write's new row passes the
// WITH CHECK expressions or fails with 42501; the owner and BYPASSRLS roles
// see everything unless FORCE; row_security = off fails where policies apply;
// the policies survive a reopen; a policy's misuses fail in PostgreSQL's words.

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <format>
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

void exec(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    if (!r) FAIL(std::string(text) + ": " + to_string(r.error()));
}

std::vector<std::string> column(Database& db, std::string_view text)
{
    auto st = db.prepare(text);
    if (!st) FAIL(std::string(text) + ": " + to_string(st.error()));
    std::vector<std::string> r;
    while (true) {
        auto more = st->step();
        if (!more) FAIL(std::string(text) + ": " + to_string(more.error()));
        if (!*more) break;
        r.push_back(format(st->column(0)).value_or("NULL"));
    }
    return r;
}

std::string state_of(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    return r ? std::string("none") : sqlstate(r.error());
}

std::string error_of(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    return r ? std::string() : to_string(r.error());
}

struct TempFile {
    std::filesystem::path path;
    explicit TempFile(std::string_view tag)
    {
        const char* dir = std::getenv("TMPDIR");
        path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-rls-{}-{}.db", tag, ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    ~TempFile()
    {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

// Two roles, a table of rows each owned by one of them, readable and writable by both.
void setup(Database& db)
{
    exec(db, "CREATE ROLE rls_a");
    exec(db, "CREATE ROLE rls_b");
    exec(db, "CREATE TABLE d (id int PRIMARY KEY, who text, pub bool, n int)");
    exec(db, "GRANT ALL ON d TO rls_a, rls_b");
}

struct Doc {
    int id;
    std::string who;
    bool pub;
    int n;
};

}

TEST_CASE("G16: the rows a role sees are the policies' model", "[sql][rls]")
{
    std::mt19937 rng(16);
    for (int round = 0; round < 4; round++) {
        auto db = open_db();
        setup(db);
        std::vector<Doc> docs;
        std::string ins = "INSERT INTO d VALUES ";
        for (int i = 0; i < 60; i++) {
            Doc x{i, rng() % 2 ? "rls_a" : "rls_b", rng() % 3 == 0, int(rng() % 10)};
            ins += std::format("{}({}, '{}', {}, {})", i ? ", " : "", x.id, x.who, x.pub ? "true" : "false", x.n);
            docs.push_back(x);
        }
        exec(db, ins);
        exec(db, "ALTER TABLE d ENABLE ROW LEVEL SECURITY");
        // round 0: no policy (nothing visible); 1: permissive own OR pub;
        // 2: + restrictive n < 7; 3: + permissive for rls_b only, n = 0.
        if (round >= 1) {
            exec(db, "CREATE POLICY own ON d USING (who = current_user)");
            exec(db, "CREATE POLICY pub ON d FOR SELECT USING (pub)");
        }
        if (round >= 2) exec(db, "CREATE POLICY small ON d AS RESTRICTIVE USING (n < 7)");
        if (round >= 3) exec(db, "CREATE POLICY zero ON d TO rls_b USING (n = 0)");
        for (std::string role: {"rls_a", "rls_b"}) {
            std::vector<std::string> want;
            for (const auto& x: docs) {
                bool permissive = round >= 1 && (x.who == role || x.pub);
                if (round >= 3 && role == "rls_b" && x.n == 0) permissive = true;
                const bool restrictive = round < 2 || x.n < 7;
                if (permissive && restrictive) want.push_back(std::to_string(x.id));
            }
            exec(db, "SET ROLE " + role);
            CHECK(column(db, "SELECT id FROM d ORDER BY id") == want);
            CHECK(column(db, "SELECT count(*) FROM d")[0] == std::to_string(want.size()));
            exec(db, "RESET ROLE");
        }
        // The owner (here the superuser) is not subject to its table's policies.
        CHECK(column(db, "SELECT count(*) FROM d")[0] == "60");
    }
}

TEST_CASE("G16: writes: USING filters, WITH CHECK refuses", "[sql][rls]")
{
    auto db = open_db();
    setup(db);
    exec(db, "INSERT INTO d VALUES (1, 'rls_a', false, 1), (2, 'rls_b', false, 2), (3, 'rls_a', true, 3)");
    exec(db, "ALTER TABLE d ENABLE ROW LEVEL SECURITY");
    exec(db, "CREATE POLICY own ON d USING (who = current_user) WITH CHECK (who = current_user AND n < 100)");
    exec(db, "SET ROLE rls_a");
    // UPDATE and DELETE touch only the visible rows.
    CHECK(column(db, "WITH u AS (UPDATE d SET n = n + 10 RETURNING id) SELECT count(*) FROM u")[0] == "2");
    exec(db, "DELETE FROM d WHERE id = 2");   // invisible: nothing
    // A new row failing WITH CHECK: 42501, the policy named.
    CHECK(state_of(db, "INSERT INTO d VALUES (4, 'rls_b', false, 0)") == "42501");
    CHECK(error_of(db, "INSERT INTO d VALUES (4, 'rls_b', false, 0)").find("new row violates row-level security policy for table \"d\"")
          != std::string::npos);
    CHECK(state_of(db, "UPDATE d SET n = 1000 WHERE id = 1") == "42501");
    CHECK(state_of(db, "UPDATE d SET who = 'rls_b' WHERE id = 1") == "42501");
    exec(db, "INSERT INTO d VALUES (5, 'rls_a', false, 5)");
    // ON CONFLICT DO UPDATE of a row the role cannot see: the USING expression's error.
    CHECK(state_of(db, "INSERT INTO d VALUES (2, 'rls_a', false, 0) ON CONFLICT (id) DO UPDATE SET n = 0") == "42501");
    // COPY FROM is refused where policies apply.
    CHECK(state_of(db, "COPY d FROM STDIN") == "0A000");
    exec(db, "RESET ROLE");
    CHECK(column(db, "SELECT id || ':' || n FROM d ORDER BY id") == std::vector<std::string>{"1:11", "2:2", "3:13", "5:5"});
}

TEST_CASE("G16: MERGE checks the target rows", "[sql][rls]")
{
    auto db = open_db();
    setup(db);
    exec(db, "INSERT INTO d VALUES (1, 'rls_a', false, 1), (2, 'rls_b', false, 2)");
    exec(db, "ALTER TABLE d ENABLE ROW LEVEL SECURITY");
    exec(db, "CREATE POLICY sel ON d FOR SELECT USING (true)");
    exec(db, "CREATE POLICY upd ON d FOR UPDATE USING (who = current_user)");
    exec(db, "SET ROLE rls_a");
    CHECK(state_of(db, "MERGE INTO d USING (VALUES (2)) s(i) ON d.id = s.i WHEN MATCHED THEN UPDATE SET n = 0") == "42501");
    exec(db, "MERGE INTO d USING (VALUES (1)) s(i) ON d.id = s.i WHEN MATCHED THEN UPDATE SET n = 0");
    exec(db, "RESET ROLE");
    CHECK(column(db, "SELECT n FROM d ORDER BY id") == std::vector<std::string>{"0", "2"});
}

TEST_CASE("G16: owner, FORCE, BYPASSRLS and row_security", "[sql][rls]")
{
    auto db = open_db();
    setup(db);
    exec(db, "CREATE ROLE rls_by BYPASSRLS");
    exec(db, "GRANT SELECT ON d TO rls_by");
    exec(db, "ALTER TABLE d OWNER TO rls_a");
    exec(db, "INSERT INTO d VALUES (1, 'rls_a', false, 1), (2, 'rls_b', false, 2)");
    exec(db, "ALTER TABLE d ENABLE ROW LEVEL SECURITY");
    exec(db, "CREATE POLICY own ON d USING (who = current_user)");
    exec(db, "SET ROLE rls_a");
    CHECK(column(db, "SELECT count(*) FROM d")[0] == "2");   // the owner
    CHECK(column(db, "SELECT row_security_active('d')")[0] == "f");
    exec(db, "RESET ROLE");
    exec(db, "ALTER TABLE d FORCE ROW LEVEL SECURITY");
    exec(db, "SET ROLE rls_a");
    CHECK(column(db, "SELECT count(*) FROM d")[0] == "1");   // forced
    CHECK(column(db, "SELECT row_security_active('d')")[0] == "t");
    exec(db, "RESET ROLE");
    exec(db, "SET ROLE rls_by");
    CHECK(column(db, "SELECT count(*) FROM d")[0] == "2");
    exec(db, "RESET ROLE");
    exec(db, "SET ROLE rls_b");
    exec(db, "SET row_security = off");
    CHECK(state_of(db, "SELECT * FROM d") == "42501");
    exec(db, "RESET row_security");
    CHECK(column(db, "SELECT id FROM d") == std::vector<std::string>{"2"});
    // A duplicate key's DETAIL does not show the values to a role under policies.
    CHECK(error_of(db, "INSERT INTO d VALUES (1, 'rls_b', false, 0)").find("Key (id)") == std::string::npos);
    exec(db, "RESET ROLE");
    // DISABLE: everyone sees everything.
    exec(db, "ALTER TABLE d DISABLE ROW LEVEL SECURITY");
    exec(db, "SET ROLE rls_b");
    CHECK(column(db, "SELECT count(*) FROM d")[0] == "2");
    exec(db, "RESET ROLE");
}

TEST_CASE("G16: a policy's misuses fail in PostgreSQL's words", "[sql][rls]")
{
    auto db = open_db();
    setup(db);
    exec(db, "CREATE VIEW v AS SELECT * FROM d");
    exec(db, "CREATE POLICY p ON d USING (true)");
    CHECK(state_of(db, "CREATE POLICY p ON d USING (true)") == "42710");
    CHECK(state_of(db, "CREATE POLICY q ON v USING (true)") == "42809");
    CHECK(state_of(db, "CREATE POLICY q ON nope USING (true)") == "42P01");
    CHECK(state_of(db, "CREATE POLICY q ON d FOR SELECT WITH CHECK (true)") == "42601");
    CHECK(state_of(db, "CREATE POLICY q ON d FOR INSERT USING (true)") == "42601");
    CHECK(state_of(db, "CREATE POLICY q ON d USING (n)") == "42804");
    CHECK(state_of(db, "CREATE POLICY q ON d USING (max(n) > 0)") == "42803");
    CHECK(state_of(db, "ALTER POLICY nope ON d USING (true)") == "42704");
    CHECK(state_of(db, "DROP POLICY nope ON d") == "42704");
    exec(db, "DROP POLICY IF EXISTS nope ON d");
    exec(db, "ALTER POLICY p ON d RENAME TO p2");
    exec(db, "COMMENT ON POLICY p2 ON d IS 'all'");
    CHECK(column(db, "SELECT policyname FROM pg_policies WHERE tablename = 'd'") == std::vector<std::string>{"p2"});
    // Only the owner changes a table's policies.
    exec(db, "SET ROLE rls_a");
    CHECK(state_of(db, "DROP POLICY p2 ON d") == "42501");
    exec(db, "RESET ROLE");
    // A policy naming another table depends on it.
    exec(db, "CREATE TABLE allow (who text)");
    exec(db, "CREATE POLICY via ON d USING (who IN (SELECT who FROM allow))");
    CHECK(state_of(db, "DROP TABLE allow") == "2BP01");
    exec(db, "DROP TABLE allow CASCADE");
    CHECK(column(db, "SELECT policyname FROM pg_policies WHERE tablename = 'd'") == std::vector<std::string>{"p2"});
    // A policy reading its own table through another's policy: the recursion is the query's error.
    exec(db, "CREATE TABLE e (x int)");
    exec(db, "GRANT ALL ON e TO rls_a");
    exec(db, "ALTER TABLE e ENABLE ROW LEVEL SECURITY");
    exec(db, "ALTER TABLE d ENABLE ROW LEVEL SECURITY");
    exec(db, "CREATE POLICY pe ON e USING (x IN (SELECT n FROM d))");
    exec(db, "CREATE POLICY pd ON d USING (n IN (SELECT x FROM e))");
    exec(db, "SET ROLE rls_a");
    CHECK(state_of(db, "SELECT * FROM e") == "42P17");
    exec(db, "RESET ROLE");
}

TEST_CASE("G16: DROP OWNED takes a role out of policies", "[sql][rls]")
{
    auto db = open_db();
    setup(db);
    exec(db, "CREATE POLICY two ON d TO rls_a, rls_b USING (true)");
    exec(db, "CREATE POLICY one ON d TO rls_a USING (true)");
    CHECK(state_of(db, "DROP ROLE rls_a") == "2BP01");
    exec(db, "DROP OWNED BY rls_a");
    CHECK(column(db, "SELECT policyname || ':' || array_to_string(roles, ',') FROM pg_policies ORDER BY 1")
          == std::vector<std::string>{"two:rls_b"});
    exec(db, "DROP ROLE rls_a");
}

TEST_CASE("G16: custom options for policies (current_setting)", "[sql][rls]")
{
    auto db = open_db();
    setup(db);
    exec(db, "INSERT INTO d VALUES (1, 'x', false, 1), (2, 'y', false, 2)");
    exec(db, "ALTER TABLE d ENABLE ROW LEVEL SECURITY");
    exec(db, "CREATE POLICY tenant ON d USING (who = current_setting('app.tenant', true))");
    exec(db, "SET ROLE rls_a");
    CHECK(column(db, "SELECT count(*) FROM d")[0] == "0");
    exec(db, "SET app.tenant = 'y'");
    CHECK(column(db, "SELECT id FROM d") == std::vector<std::string>{"2"});
    exec(db, "RESET app.tenant");
    CHECK(column(db, "SELECT count(*) FROM d")[0] == "0");
    exec(db, "RESET ROLE");
    CHECK(state_of(db, "SHOW app.never_set") == "42704");
    CHECK(state_of(db, "SET app. = 1") != "none");
}

TEST_CASE("G16: policies survive a reopen", "[sql][rls]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        TempFile f(kind == StoreKind::oltp ? "oltp" : "mem");
        {
            auto db = Database::open(f.path.string(), kind);
            REQUIRE(db);
            setup(*db);
            exec(*db, "INSERT INTO d VALUES (1, 'rls_a', false, 1), (2, 'rls_b', false, 2), (3, 'rls_b', true, 3)");
            exec(*db, "ALTER TABLE d ENABLE ROW LEVEL SECURITY");
            exec(*db, "CREATE POLICY own ON d USING (who = current_user)");
            exec(*db, "CREATE POLICY pub ON d AS PERMISSIVE FOR SELECT TO rls_a USING (pub)");
            exec(*db, "CREATE POLICY small ON d AS RESTRICTIVE USING (n < 3)");
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(f.path.string(), kind);
            REQUIRE(db);
            exec(*db, "SET ROLE rls_a");
            CHECK(column(*db, "SELECT id FROM d ORDER BY id") == std::vector<std::string>{"1"});
            exec(*db, "RESET ROLE");
            exec(*db, "SET ROLE rls_b");
            CHECK(column(*db, "SELECT id FROM d ORDER BY id") == std::vector<std::string>{"2"});
            exec(*db, "RESET ROLE");
            CHECK(column(*db, "SELECT policyname FROM pg_policies ORDER BY 1") == std::vector<std::string>{"own", "pub", "small"});
            CHECK(column(*db, "SELECT relrowsecurity::text FROM pg_class WHERE relname = 'd'")[0] == "true");
            REQUIRE(db->close());
        }
    }
}

// H-R5 (docs/pg-gaps-cluster-review.md): a security_invoker view reads its
// relations with the reader's privileges and policies, whatever view encloses
// it; a view of its owner's with the owner's. Its options survive a reopen
// (WITH at CREATE VIEW, ALTER VIEW SET and RESET).
TEST_CASE("H-R5: security_invoker views read as the reader, after a reopen too", "[sql][rls]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        TempFile f(kind == StoreKind::oltp ? "inv-oltp" : "inv-mem");
        {
            auto db = Database::open(f.path.string(), kind);
            REQUIRE(db);
            setup(*db);
            exec(*db, "CREATE ROLE rls_c");
            exec(*db, "INSERT INTO d VALUES (1, 'rls_a', false, 1), (2, 'rls_b', false, 2), (3, 'rls_c', false, 3)");
            exec(*db, "ALTER TABLE d ENABLE ROW LEVEL SECURITY");
            exec(*db, "CREATE POLICY own ON d USING (who = current_user)");
            exec(*db, "CREATE VIEW v_owner AS SELECT id FROM d");
            exec(*db, "CREATE VIEW v_inv WITH (security_invoker) AS SELECT id FROM d");
            exec(*db, "CREATE VIEW v_later AS SELECT id FROM d");
            exec(*db, "ALTER VIEW v_later SET (security_invoker = on, security_barrier = true)");
            exec(*db, "ALTER VIEW v_later RESET (security_barrier)");
            exec(*db, "CREATE VIEW v_outer AS SELECT id FROM v_inv");
            exec(*db, "GRANT SELECT ON v_owner, v_inv, v_later, v_outer TO rls_a, rls_b, rls_c");
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(f.path.string(), kind);
            REQUIRE(db);
            CHECK(column(*db, "SELECT relname || ' ' || coalesce(reloptions::text, '-') FROM pg_class WHERE relname LIKE 'v\\_%' ORDER BY 1")
                  == std::vector<std::string>{"v_inv {security_invoker=true}", "v_later {security_invoker=on}", "v_outer -", "v_owner -"});
            // The owner (the bootstrap superuser) sees every row through its view.
            exec(*db, "SET ROLE rls_a");
            CHECK(column(*db, "SELECT count(*) FROM v_owner") == std::vector<std::string>{"3"});
            CHECK(column(*db, "SELECT id FROM v_inv") == std::vector<std::string>{"1"});
            CHECK(column(*db, "SELECT id FROM v_later") == std::vector<std::string>{"1"});
            // Inside an owner's view an invoker view is still the reader's.
            CHECK(column(*db, "SELECT id FROM v_outer") == std::vector<std::string>{"1"});
            exec(*db, "RESET ROLE");
            exec(*db, "REVOKE SELECT ON d FROM rls_c");
            exec(*db, "SET ROLE rls_c");
            CHECK(column(*db, "SELECT count(*) FROM v_owner") == std::vector<std::string>{"3"});
            CHECK(error_of(*db, "SELECT id FROM v_inv").starts_with("permission denied for table d"));
            CHECK(state_of(*db, "SELECT id FROM v_outer") == "42501");
            exec(*db, "RESET ROLE");
            // Misuses in PostgreSQL's words.
            CHECK(error_of(*db, "ALTER VIEW v_inv SET (nosuch = 1)").starts_with("unrecognized parameter \"nosuch\""));
            CHECK(error_of(*db, "ALTER VIEW d SET (security_invoker = true)").starts_with("\"d\" is not a view"));
            CHECK(state_of(*db, "CREATE VIEW v_chk WITH (check_option = local) AS SELECT DISTINCT id FROM d") == "0A000");
            REQUIRE(db->close());
        }
    }
}

// A policy reading a column in a subquery (M3 Q4: a tree, its table's columns by attnum):
// RENAME COLUMN is followed into it, at its top and in its subqueries. Refused from
// 2026-12-22 until Q4 (its text would have kept the old name, every read of the table
// then failing with 42703).
// G7b2 (docs/sql-pg-gaps-design.md): the law of a view's columns: a query of a role is run if the columns of
// the view it reads are among those granted, and one that reads none if any is.
TEST_CASE("G7b2: a role reads the columns of a view it was granted", "[sql][rls]")
{
    auto db = open_db();
    exec(db, "CREATE TABLE t (a int, b int, c int); INSERT INTO t VALUES (1, 2, 3), (4, 5, 6);"
             "CREATE VIEW v AS SELECT a, b, c FROM t; CREATE VIEW owned AS SELECT a, b, c FROM v; CREATE ROLE r;"
             "CREATE TABLE seen (a int); INSERT INTO seen VALUES (1); GRANT SELECT ON seen TO r;");
    struct Q {
        const char* text;
        unsigned reads;   // a: 1, b: 2, c: 4
    };
    const Q queries[] = {
        {"SELECT count(*) FROM v", 0},
        {"SELECT a FROM v", 1},
        {"SELECT * FROM v", 7},
        {"SELECT v FROM v", 7},
        {"SELECT a + b FROM v", 3},
        {"SELECT a FROM v WHERE c > 0", 5},
        {"SELECT a FROM v ORDER BY b", 3},
        {"SELECT max(b) FROM v GROUP BY c", 6},
        {"SELECT x.p FROM v AS x (p, q, s)", 1},
        {"SELECT s.a FROM (SELECT a, b FROM v) s", 3},
        {"WITH w AS (SELECT c FROM v) SELECT 1 FROM w", 4},
        {"SELECT 1 FROM v JOIN seen USING (a)", 1},
        {"SELECT 1 FROM v NATURAL JOIN seen", 1},
        {"SELECT (SELECT b FROM v WHERE v.a = seen.a) FROM seen", 3},
        {"SELECT 1 FROM seen WHERE EXISTS (SELECT FROM v WHERE v.c = seen.a)", 4},
        {"SELECT a FROM v UNION SELECT c FROM v", 5},
    };
    for (const std::string view: {"v", "owned"}) {
        for (unsigned granted = 0; granted < 8; granted++) {
            exec(db, "REVOKE ALL ON " + view + " FROM r");
            for (int i = 0; i < 3; i++) {
                if (granted & (1u << i)) exec(db, std::format("GRANT SELECT ({}) ON {} TO r", "abc"[i], view));
            }
            exec(db, "SET ROLE r");
            for (const auto& q: queries) {
                std::string text = q.text;
                for (size_t at = 0; view != "v" && (at = text.find("FROM v", at)) != text.npos; at += 6) text.replace(at, 6, "FROM " + view + " AS v");
                if (const size_t at = text.find("AS v AS x"); at != text.npos) text.replace(at, 9, "AS x");
                INFO(text << ", granted " << granted);
                const bool may = q.reads ? (q.reads & ~granted) == 0 : granted != 0;
                CHECK(state_of(db, text) == (may ? "none" : "42501"));
            }
            for (int i = 0; i < 3; i++) {
                CHECK(column(db, std::format("SELECT has_column_privilege('{}', '{}', 'SELECT')", view, "abc"[i]))[0] == (granted & (1u << i) ? "t" : "f"));
            }
            exec(db, "RESET ROLE");
        }
    }
    // What the view reads is asked of its owner; of the reader for a security_invoker view.
    exec(db, "REVOKE ALL ON v FROM r; GRANT SELECT (a) ON v TO r; CREATE VIEW mine WITH (security_invoker = true) AS SELECT a, b FROM v; GRANT SELECT ON mine TO r; SET ROLE r");
    CHECK(state_of(db, "SELECT a FROM mine") == "42501");
    exec(db, "RESET ROLE; GRANT SELECT (b) ON v TO r; SET ROLE r");
    CHECK(column(db, "SELECT a FROM mine ORDER BY 1") == std::vector<std::string>{"1", "4"});
    exec(db, "RESET ROLE");
    CHECK(state_of(db, "DROP ROLE r") == "2BP01");
}

TEST_CASE("G16: a column a policy's subquery reads is renamed in the policy", "[sql][rls]")
{
    auto db = open_db();
    exec(db, "CREATE ROLE rls_c");
    exec(db, "CREATE TABLE u (x int, b int)");
    exec(db, "CREATE TABLE t (a int, b int, \"Q\" int, z int, y int)");
    exec(db, "INSERT INTO u VALUES (1, 1)");
    exec(db, "INSERT INTO t VALUES (1, 1, 0, 0, 0), (2, 2, 0, 0, 0)");
    exec(db, "ALTER TABLE t ENABLE ROW LEVEL SECURITY");
    exec(db, "CREATE POLICY p ON t USING (a IN (SELECT x FROM u) AND EXISTS (SELECT 1 FROM u WHERE x = b))");
    exec(db, "CREATE POLICY w ON t USING (true) WITH CHECK (z = (SELECT max(\"Q\") FROM t t2))");
    exec(db, "GRANT SELECT, INSERT ON t, u TO rls_c");
    exec(db, "ALTER TABLE t RENAME COLUMN b TO c");
    exec(db, "ALTER TABLE t RENAME COLUMN a TO aa");
    exec(db, "ALTER TABLE t RENAME COLUMN \"Q\" TO q");
    exec(db, "ALTER TABLE t RENAME COLUMN z TO zz");
    exec(db, "ALTER TABLE t RENAME COLUMN y TO yy");   // named by no policy
    // The subquery's b is u's (its own scope first, as PostgreSQL's).
    CHECK(column(db, "SELECT policyname || ': ' || coalesce(qual, '') || ' / ' || coalesce(with_check, '') FROM pg_policies ORDER BY 1") ==
          std::vector<std::string>{
              "p: ((aa IN ( SELECT u.x\n   FROM u)) AND (EXISTS ( SELECT 1\n   FROM u\n  WHERE (u.x = u.b)))) / ",
              "w: true / (zz = ( SELECT max(t2.q) AS max\n   FROM t t2))"});
    // w reads its own table (infinite recursion for a role it applies to, as PostgreSQL's).
    exec(db, "DROP POLICY w ON t");
    exec(db, "SET ROLE rls_c");
    CHECK(column(db, "SELECT aa FROM t") == std::vector<std::string>{"1"});
    CHECK(state_of(db, "INSERT INTO t (aa) VALUES (7)") == "42501");
    exec(db, "INSERT INTO t (aa) VALUES (1)");
    exec(db, "RESET ROLE");
}

// A relation a policy reads, renamed: the policy names it anew (M3 Q4: by RID, its text
// printed from its tree); its table's rows as before. It named the old one, every read
// of the table failing with 42P01.
TEST_CASE("G16: a relation a policy reads, renamed, is renamed in the policy", "[sql][rls]")
{
    auto db = open_db();
    exec(db, "CREATE ROLE rls_r");
    exec(db, "CREATE TABLE u (x int)");
    exec(db, "INSERT INTO u VALUES (1)");
    exec(db, "CREATE TABLE t (a int)");
    exec(db, "INSERT INTO t VALUES (1), (2)");
    exec(db, "ALTER TABLE t ENABLE ROW LEVEL SECURITY");
    exec(db, "CREATE POLICY p ON t USING (a IN (SELECT x FROM u) AND EXISTS (SELECT 1 FROM public.u WHERE u.x = 1 AND 'u' <> ''))");
    exec(db, "CREATE POLICY w ON t FOR INSERT WITH CHECK (a > (SELECT min(y.x) FROM u y))");
    exec(db, "GRANT SELECT, INSERT ON t, u TO rls_r");
    exec(db, "ALTER TABLE u RENAME TO uu");
    CHECK(column(db, "SELECT policyname || ': ' || coalesce(qual, with_check) FROM pg_policies ORDER BY 1") ==
          std::vector<std::string>{
              "p: ((a IN ( SELECT uu.x\n   FROM uu)) AND (EXISTS ( SELECT 1\n   FROM uu\n  WHERE ((uu.x = 1) AND ('u'::text <> ''::text)))))",
              "w: (a > ( SELECT min(y.x) AS min\n   FROM uu y))"});
    exec(db, "SET ROLE rls_r");
    CHECK(column(db, "SELECT a FROM t") == std::vector<std::string>{"1"});
    CHECK(state_of(db, "INSERT INTO t VALUES (0)") == "42501");
    exec(db, "INSERT INTO t VALUES (5)");
    exec(db, "RESET ROLE");
}

// DROP FUNCTION of a function a policy calls: RESTRICT refused, CASCADE drops the policy
// (PostgreSQL's dependency; it was dropped under the policy, every read of its table then
// failing with 42883).
TEST_CASE("G16: a function a policy calls is not dropped under it", "[sql][rls]")
{
    auto db = open_db();
    exec(db, "CREATE FUNCTION ok(int) RETURNS bool LANGUAGE sql IMMUTABLE AS 'SELECT $1 > 0'");
    exec(db, "CREATE TABLE t (a int)");
    exec(db, "ALTER TABLE t ENABLE ROW LEVEL SECURITY");
    exec(db, "CREATE POLICY p ON t USING (ok(a))");
    exec(db, "CREATE POLICY q ON t FOR INSERT WITH CHECK (ok(a + 1))");
    exec(db, "CREATE POLICY z ON t USING (a = 0)");
    CHECK(error_of(db, "DROP FUNCTION ok(int)") ==
          "cannot drop function ok(integer) because other objects depend on it\n"
          "DETAIL:  policy p on table t depends on function ok(integer)\n"
          "policy q on table t depends on function ok(integer)\n"
          "HINT:  Use DROP ... CASCADE to drop the dependent objects too. (SQLSTATE 2BP01)");   // PostgreSQL 19's
    exec(db, "DROP FUNCTION ok(int) CASCADE");
    CHECK(column(db, "SELECT policyname FROM pg_policies") == std::vector<std::string>{"z"});
}
