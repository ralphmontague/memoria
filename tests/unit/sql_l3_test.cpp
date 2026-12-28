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

// The laws of L3 trees (docs/sql-stored-expressions-design.md, 3; S1): an expression of
// each kind a definition may hold, over a table's columns.

#include "../../dsl-engine/sql/lib/analyze/l3.hpp"
#include "../../dsl-engine/sql/lib/analyze/analyze.hpp"

#include <memoria/sql/errors.hpp>
#include <memoria/sql/parser.hpp>

#include <catch2/catch_test_macros.hpp>

#include <map>
#include <optional>
#include <random>
#include <string>
#include <vector>

using namespace memoria::sql;

namespace {

Table table_abc()
{
    Table t;
    t.name = "t";
    for (const char* n: {"a", "b", "c", "js", "arr", "dropped_gap", "s"}) {
        Column c;
        c.name = n;
        t.cols.push_back(c);
    }
    // attnums with a gap (a column dropped before `s`): trees keep attnums, not positions.
    int16_t k = 1;
    for (auto& c: t.cols) c.attnum = k++;
    t.cols.back().attnum = 9;
    t.natts = 9;
    return t;
}

ExprH parse(const std::string& e)
{
    auto stmts = parse_sql("SELECT " + e + " FROM t");
    REQUIRE(stmts);
    REQUIRE(stmts->size() == 1);
    const QueryH q = statement_query(*stmts->at(0));   // B6e3: its item's, the parse's document kept
    REQUIRE(q);
    REQUIRE(q->items().size() == 1);
    return ExprH::l2(stmts->at(0)->item.doc, q->items()[0].expr());
}

l3::Tree tree(const std::string& e, const l3::Scope& s)
{
    auto t = l3::of(*parse(e), s);
    if (!t) FAIL(e + ": " + sql_message(t.error()));
    return std::move(*t);
}

const std::vector<std::string> Kinds = {
    "1", "-1", "1.5", "'it''s'", "NULL", "true", "B'0101'",
    "a", "t.a", "s",
    "-a", "NOT (a > 0)",
    "a + b * 2", "a = 1 AND b <> 2 OR c IS NULL",
    "lower(s)", "coalesce(a, b, 0)", "count(*)", "round(a::numeric, 2)", "make_interval(days => a)",
    "concat_ws(',', VARIADIC arr)", "current_date",
    "CASE WHEN a > 0 THEN 'p' WHEN a < 0 THEN 'n' ELSE 'z' END", "CASE a WHEN 1 THEN 'one' END",
    "a::text", "CAST(a AS numeric(10, 2))", "s::varchar(5)",
    "a IS NOT NULL", "(a > 0) IS TRUE", "a IS DISTINCT FROM b",
    "a BETWEEN 1 AND 10", "a NOT BETWEEN SYMMETRIC 10 AND 1",
    "a IN (1, 2, 3)", "a NOT IN (1)",
    "s LIKE 'x%'", "s NOT ILIKE 'x%'", "s LIKE 'x!%' ESCAPE '!'",
    "ROW(a, b)", "(a, b) = (1, 2)",
    "ARRAY[a, b]", "arr[1]", "arr[1:2]", "arr[:2]", "(arr[1:2])[1]",
    "a = ANY (arr)", "a < ALL (arr)",
    "(js).f",
    "s COLLATE \"C\"",
    "js IS JSON OBJECT WITH UNIQUE KEYS", "js IS NOT JSON",
    "json_object('k': a ABSENT ON NULL RETURNING jsonb)", "json_array(a, b NULL ON NULL)",
    "json_value(js, '$.a' RETURNING int DEFAULT 0 ON EMPTY ERROR ON ERROR)",
};

}   // namespace

TEST_CASE("sql l3: L1, an expression of each kind reads back as itself", "[sql][l3]")
{
    const Table t = table_abc();
    const l3::Scope s{&t};
    for (const auto& k: Kinds) {
        INFO(k);
        auto e = parse(k);
        auto r = l3::check_round_trip(*e, s, "the test's");
        if (!r) FAIL(sql_message(r.error()));
        auto tr = tree(k, s);
        auto back = l3::to_ast(tr.root(), s);
        REQUIRE(back);
        auto again = l3::of(**back, s);
        REQUIRE(again);
        CHECK(l3::equal(tr, *again));
        CHECK(l3::hash(tr) == l3::hash(*again));
    }
}

TEST_CASE("sql l3: L2, trees are equal when the meanings are", "[sql][l3]")
{
    const Table t = table_abc();
    const l3::Scope s{&t};
    auto same = [&](const std::string& x, const std::string& y) {
        INFO(x << " vs " << y);
        auto a = tree(x, s), b = tree(y, s);
        CHECK(l3::equal(a, b));
        CHECK(l3::hash(a) == l3::hash(b));
    };
    auto differ = [&](const std::string& x, const std::string& y) {
        INFO(x << " vs " << y);
        CHECK_FALSE(l3::equal(tree(x, s), tree(y, s)));
    };
    same("a + 1", "t.a + 1");
    same("a + 1", "(a + 1)");
    same("lower(s)", "LOWER(s)");
    same("a   >   0", "a > 0");
    differ("a + 1", "a + 2");
    differ("a + 1", "b + 1");
    differ("a > 0", "a >= 0");
    differ("a IN (1, 2)", "a NOT IN (1, 2)");
    // What the text dropped: a call's named argument, SQL/JSON's clauses.
    differ("make_interval(days => a)", "make_interval(a)");
    differ("json_object('k': a ABSENT ON NULL)", "json_object('k': a NULL ON NULL)");
    differ("(arr[1:2])[1]", "arr[1:2][1]");
}

TEST_CASE("sql l3: L3, a tree names columns by attnum", "[sql][l3]")
{
    Table t = table_abc();
    const auto before = tree("s || a::text", l3::Scope{&t});
    t.cols[0].name = "aa";      // a renamed
    t.cols.back().name = "ss";  // s renamed
    const l3::Scope s{&t};
    auto back = l3::to_ast(before.root(), s);
    REQUIRE(back);
    CHECK(expr_sql_text(**back) == expr_sql_text(*parse("ss || aa::text")));
    CHECK(l3::equal(before, tree("ss || aa::text", s)));
    // M4 B2c3c: read as L2 items of one document, the tree's alone.
    REQUIRE((*back)->is_l2());
    CHECK((*back)->args()[0].is_l2());
    CHECK((*back)->args()[1].is_l2());
    CHECK((*back)->args()[1].args()[0].is_l2());
    CHECK((*back)->args()[0].l2_map().holder() == (*back)->args()[1].args()[0].l2_map().holder());
}

TEST_CASE("sql l3: a domain's VALUE is attnum 0", "[sql][l3]")
{
    const l3::Scope s{nullptr, true};
    auto e = tree("value > 0 AND value < 100", s);
    auto back = l3::to_ast(e.root(), s);
    REQUIRE(back);
    CHECK(expr_sql_text(**back) == "((value > 0) AND (value < 100))");
    auto r = l3::of(*parse("a > 0"), s);
    REQUIRE_FALSE(r);
    CHECK(sqlstate(r.error()) == "42703");
}

TEST_CASE("sql l3: what a stored expression does not hold", "[sql][l3]")
{
    const Table t = table_abc();
    const l3::Scope s{&t};
    for (const char* x: {"(SELECT 1)", "EXISTS (SELECT 1)", "a IN (SELECT 1)", "$1", "count(*) OVER ()"}) {
        INFO(x);
        auto r = l3::of(*parse(x), s);
        REQUIRE_FALSE(r);
        CHECK(sqlstate(r.error()) == "0A000");
        CHECK(l3::check_round_trip(*parse(x), s, "the test's"));   // not checked: L3 does not hold it
    }
    auto r = l3::of(*parse("nope + 1"), s);
    REQUIRE_FALSE(r);
    CHECK(sqlstate(r.error()) == "42703");
}

// S2: the comparisons of definitions are the trees' (D5).
#include <memoria/sql/database.hpp>

namespace {

std::string run(Database& db, const std::string& sql)
{
    auto r = db.exec(sql);
    return r ? std::string("ok") : sqlstate(r.error());
}

}   // namespace

TEST_CASE("sql l3: S2, CHECKs merge, indexes match and ON CONFLICT infers by trees", "[sql][l3]")
{
    auto db = Database::open();
    REQUIRE(db);
    // A partition's CHECK of its table's qualifier is its parent's (PostgreSQL compares
    // the analyzed trees; the deparsed texts differed: (p1.a > 0), (a > 0)).
    CHECK(run(*db, "CREATE TABLE p (a int, b text) PARTITION BY LIST (a)") == "ok");
    CHECK(run(*db, "ALTER TABLE p ADD CONSTRAINT c CHECK (a > 0)") == "ok");
    CHECK(run(*db, "CREATE TABLE p1 (a int, b text, CONSTRAINT c CHECK (p1.a > 0))") == "ok");
    CHECK(run(*db, "ALTER TABLE p ATTACH PARTITION p1 FOR VALUES IN (1)") == "ok");
    CHECK(run(*db, "CREATE TABLE p2 (a int, b text, CONSTRAINT c CHECK (a >= 0))") == "ok");
    CHECK(run(*db, "ALTER TABLE p ATTACH PARTITION p2 FOR VALUES IN (2)") == "42804");
    // A partition's index of the parent's expression, its column elsewhere in the
    // partition (attnums differ; the trees are over the partition).
    CHECK(run(*db, "CREATE TABLE q (a int, s text) PARTITION BY LIST (a)") == "ok");
    CHECK(run(*db, "CREATE TABLE q1 (s text, a int)") == "ok");
    CHECK(run(*db, "CREATE INDEX q1_l ON q1 (lower(s))") == "ok");
    CHECK(run(*db, "ALTER TABLE q ATTACH PARTITION q1 FOR VALUES IN (1)") == "ok");
    CHECK(run(*db, "CREATE INDEX q_l ON q (lower(s))") == "ok");
    auto st = db->prepare("SELECT count(*) FROM pg_indexes WHERE tablename = 'q1'");
    REQUIRE(st);
    REQUIRE(st->step());
    CHECK(st->column(0).i == 1);   // q1_l attached, not another made
    // ON CONFLICT's target: the index's expression and predicate, as trees.
    CHECK(run(*db, "CREATE TABLE u (a int, s text)") == "ok");
    CHECK(run(*db, "CREATE UNIQUE INDEX u_l ON u (lower(s)) WHERE a > 0") == "ok");
    CHECK(run(*db, "INSERT INTO u VALUES (1, 'X') ON CONFLICT ((lower(s))) WHERE a > 0 DO NOTHING") == "ok");
    CHECK(run(*db, "INSERT INTO u VALUES (1, 'x') ON CONFLICT ((LOWER(u.s))) WHERE (a > 0) DO NOTHING") == "ok");
    CHECK(run(*db, "INSERT INTO u VALUES (1, 'x') ON CONFLICT ((upper(s))) WHERE a > 0 DO NOTHING") == "42P10");
    CHECK(run(*db, "INSERT INTO u VALUES (1, 'x') ON CONFLICT ((lower(s))) WHERE a > -1 DO NOTHING") == "42P10");
    CHECK(run(*db, "INSERT INTO u VALUES (1, 'x') ON CONFLICT ((lower(s))) WHERE a > 1 DO NOTHING") == "ok");   // implies a > 0
}

// S3: an index's object keeps its definition (an IndexDef); a store's open reads it, not
// its SQL. L4: the indexes after a reopen are the indexes before.
#include <memoria/sql/value.hpp>

#include <algorithm>
#include <filesystem>
#include <format>
#include <unistd.h>

namespace {

std::vector<std::string> column_of(Database& db, const std::string& sql)
{
    std::vector<std::string> r;
    auto st = db.prepare(sql);
    REQUIRE(st);
    while (true) {
        auto more = st->step();
        REQUIRE(more);
        if (!*more) break;
        r.push_back(format(st->column(0)).value_or("NULL"));
    }
    return r;
}

const char* IndexDefs = "SELECT indexname || ': ' || indexdef FROM pg_indexes WHERE schemaname = 'public' ORDER BY 1";

}   // namespace

TEST_CASE("sql l3: S3, indexes by their definitions after a reopen", "[sql][l3]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-l3-ix-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::vector<std::string> before;
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            for (const char* s: {
                     "CREATE TABLE t (a int, dropped int, b text, c numeric, j jsonb, v tsvector)",
                     "ALTER TABLE t DROP COLUMN dropped",   // attnums with a gap
                     "CREATE INDEX t_a ON t (a DESC NULLS LAST)",
                     "CREATE UNIQUE INDEX t_lb ON t (lower(b)) WHERE a > 0 AND c IS NOT NULL",
                     "CREATE INDEX t_inc ON t (a) INCLUDE (b, c)",
                     "CREATE INDEX t_ops ON t (b text_pattern_ops, (a + 1) DESC)",
                     "CREATE UNIQUE INDEX t_nnd ON t (a, b) NULLS NOT DISTINCT",
                     "CREATE INDEX t_with ON t (c) WITH (fillfactor = 70)",
                     "CREATE INDEX t_gin ON t USING gin (j jsonb_path_ops)",
                     "CREATE INDEX t_gist ON t USING gist (v)",
                     "INSERT INTO t VALUES (1, 'X', 1.5, '{\"k\": 1}', 'a b')",
                 }) {
                INFO(s);
                CHECK(run(*db, s) == "ok");
            }
            before = column_of(*db, IndexDefs);
            REQUIRE(before.size() == 8);
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            CHECK(column_of(*db, IndexDefs) == before);
            // A renamed column: the definitions keep attnums; the text names the new name.
            CHECK(run(*db, "ALTER TABLE t RENAME COLUMN b TO bb") == "ok");
            CHECK(run(*db, "INSERT INTO t VALUES (2, 'x', 2, '{}', 'c')") == "23505");   // t_lb: lower('x')
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            auto after = column_of(*db, IndexDefs);
            REQUIRE(after.size() == 8);
            for (const auto& x: after) {
                INFO(x);
                CHECK(x.find("(b)") == std::string::npos);
                CHECK(x.find("(b ") == std::string::npos);
                CHECK(x.find(" b,") == std::string::npos);
                CHECK(x.find("(b,") == std::string::npos);
            }
            CHECK(std::ranges::any_of(after, [](const std::string& x) { return x.find("lower(bb)") != std::string::npos; }));
            CHECK(run(*db, "INSERT INTO t VALUES (3, 'X', 3, '{}', 'd')") == "23505");
            REQUIRE(db->close());
        }
        std::filesystem::remove(path, ec);
    }
}

// S5: a trigger's WHEN as a tree over the table's attnums, NEW's and OLD's.
TEST_CASE("sql l3: S5, a trigger's WHEN after a rename of its column and a reopen", "[sql][l3]")
{
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-l3-tg-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        const char* defs = "SELECT tgname || ': ' || pg_get_triggerdef(oid) FROM pg_trigger ORDER BY 1";
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            for (const char* s: {
                     "CREATE TABLE t (a int, gone int, b int)",
                     "ALTER TABLE t DROP COLUMN gone",
                     "CREATE FUNCTION f() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN NEW.b := NEW.b + 1; RETURN NEW; END $$",
                     "CREATE TRIGGER tg_a BEFORE INSERT ON t FOR EACH ROW WHEN (NEW.a > 0) EXECUTE FUNCTION f()",
                     "CREATE TRIGGER tg_d BEFORE UPDATE ON t FOR EACH ROW WHEN (OLD.* IS DISTINCT FROM NEW.*) EXECUTE FUNCTION f()",
                     "CREATE TRIGGER tg_r BEFORE UPDATE ON t FOR EACH ROW WHEN (OLD IS DISTINCT FROM NEW) EXECUTE FUNCTION f()",
                     "INSERT INTO t VALUES (1, 0), (-1, 0)",
                     // The bug S5 fixes: WHEN named the old column after the rename.
                     "ALTER TABLE t RENAME COLUMN a TO c",
                     "INSERT INTO t VALUES (2, 0), (-2, 0)",
                 }) {
                INFO(s);
                CHECK(run(*db, s) == "ok");
            }
            CHECK(column_of(*db, "SELECT c || ':' || b FROM t ORDER BY c") == std::vector<std::string>{"-2:0", "-1:0", "1:1", "2:1"});
            auto d = column_of(*db, defs);
            REQUIRE(d.size() == 3);
            CHECK(d[0].find("WHEN ((new.c > 0))") != std::string::npos);
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            CHECK(column_of(*db, defs)[0].find("WHEN ((new.c > 0))") != std::string::npos);
            CHECK(run(*db, "ALTER TABLE t RENAME COLUMN c TO e") == "ok");
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            CHECK(column_of(*db, defs)[0].find("WHEN ((new.e > 0))") != std::string::npos);
            CHECK(run(*db, "INSERT INTO t VALUES (3, 0)") == "ok");
            CHECK(column_of(*db, "SELECT b FROM t WHERE e = 3") == std::vector<std::string>{"1"});
            CHECK(run(*db, "UPDATE t SET b = 10 WHERE e = 3") == "ok");   // tg_d, tg_r: changed rows, b + 2
            CHECK(column_of(*db, "SELECT b FROM t WHERE e = 3") == std::vector<std::string>{"12"});
            REQUIRE(db->close());
        }
        std::filesystem::remove(path, ec);
    }
}

// S4a: a table's object keeps its definition (a TableDef) beside its SQL; a store's open
// reads it. L4: the catalog after a reopen is the catalog before; in builds with
// assertions the open checks each definition against the table its SQL makes.
TEST_CASE("sql l3: S4a, tables by their definitions after a reopen", "[sql][l3]")
{
    const char* catalog[] = {
        "SELECT attrelid::regclass || '.' || attname || ' ' || attnum || ' ' || format_type(atttypid, atttypmod) || ' ' || attnotnull"
        "  || ' ' || coalesce(attidentity, '') || coalesce(attgenerated, '') || ' ' || coalesce((SELECT collname FROM pg_collation c WHERE c.oid = attcollation), '')"
        "  FROM pg_attribute WHERE attrelid IN (SELECT oid FROM pg_class WHERE relnamespace = 'public'::regnamespace AND relkind IN ('r', 'p'))"
        "  AND attnum > 0 AND NOT attisdropped ORDER BY 1",
        "SELECT adrelid::regclass || ' ' || adnum || ' ' || pg_get_expr(adbin, adrelid) FROM pg_attrdef ORDER BY 1",
        "SELECT conrelid::regclass || ' ' || conname || ' ' || contype || ' ' || convalidated || ' ' || conislocal || ' ' || pg_get_constraintdef(oid)"
        "  FROM pg_constraint WHERE connamespace = 'public'::regnamespace ORDER BY 1",
        "SELECT relname || ' ' || relpersistence || ' ' || relrowsecurity || ' ' || relforcerowsecurity || ' ' || coalesce(array_to_string(reloptions, ','), '')"
        "  || ' ' || coalesce(pg_get_partkeydef(oid), '') FROM pg_class WHERE relnamespace = 'public'::regnamespace AND relkind IN ('r', 'p') ORDER BY 1",
    };
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-l3-tab-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::vector<std::vector<std::string>> before;
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            for (const char* s: {
                     "CREATE TYPE mood AS ENUM ('sad', 'ok')",
                     "CREATE DOMAIN pos AS int DEFAULT 1 CHECK (VALUE > 0)",
                     "CREATE TYPE pair AS (x int, y text)",
                     "CREATE TABLE t (id int GENERATED ALWAYS AS IDENTITY, gone int, n serial, m mood DEFAULT 'ok', p pos, ps pos[],"
                     "  pr pair, s text COLLATE \"C\" NOT NULL, v varchar(12), q numeric(10, 2) DEFAULT 1.5,"
                     "  g int GENERATED ALWAYS AS (n * 2) STORED, CONSTRAINT t_pk PRIMARY KEY (id) INCLUDE (s),"
                     "  CONSTRAINT t_u UNIQUE (s, v), CHECK (q > 0 AND length(s) < 100)) WITH (fillfactor = 80)",
                     "ALTER TABLE t DROP COLUMN gone",
                     "ALTER TABLE t ADD CONSTRAINT t_nv CHECK (n > 0) NOT VALID",
                     "ALTER TABLE t ENABLE ROW LEVEL SECURITY",
                     "ALTER TABLE t FORCE ROW LEVEL SECURITY",
                     "ALTER TABLE t RENAME COLUMN v TO vv",
                     "CREATE UNLOGGED TABLE u (a int)",
                     "CREATE TABLE pt (a int NOT NULL, b text, c date) PARTITION BY RANGE (a, (lower(b)))",
                     "CREATE TABLE pt1 PARTITION OF pt FOR VALUES FROM (0, 'a') TO (10, 'z')",
                     "CREATE TABLE pt2 (a int NOT NULL, b text, c date, CHECK (c > '2000-01-01'))",
                     "ALTER TABLE pt ATTACH PARTITION pt2 FOR VALUES FROM (10, 'z') TO (20, 'z')",
                     "INSERT INTO t (m, p, s, vv) VALUES ('sad', 3, 'x', 'y')",
                     // A sequence renamed after its table's last write: the open names it.
                     "CREATE SEQUENCE sq",
                     "CREATE TABLE w (k bigint DEFAULT nextval('sq'))",
                     "ALTER SEQUENCE sq RENAME TO sq2",
                 }) {
                INFO(s);
                CHECK(run(*db, s) == "ok");
            }
            for (const char* q: catalog) before.push_back(column_of(*db, q));
            REQUIRE(db->close());
        }
        auto db = Database::open(path.string(), kind);
        if (!db) FAIL(memoria::to_string(db.error()));
        for (size_t i = 0; i < std::size(catalog); i++) {
            INFO(catalog[i]);
            CHECK(column_of(*db, catalog[i]) == before[i]);
        }
        CHECK(column_of(*db, "SELECT id || ' ' || n || ' ' || m || ' ' || p || ' ' || g FROM t") == std::vector<std::string>{"1 1 sad 3 2"});
        CHECK(run(*db, "INSERT INTO t (s, vv) VALUES ('z', 'w')") == "ok");
        CHECK(column_of(*db, "SELECT id || ' ' || n || ' ' || m || ' ' || p || ' ' || q FROM t WHERE s = 'z'") == std::vector<std::string>{"2 2 ok 1 1.50"});
        CHECK(run(*db, "INSERT INTO t (s, vv, p) VALUES ('w', 'w', 0)") == "23514");
        REQUIRE(db->close());
        std::filesystem::remove(path, ec);
    }
}

// S4a: a domain's object keeps its definition (a DomainDef); the open reads it.
TEST_CASE("sql l3: S4a, domains by their definitions after a reopen", "[sql][l3]")
{
    const char* catalog[] = {
        "SELECT typname || ' ' || format_type(typbasetype, typtypmod) || ' ' || typnotnull || ' ' || coalesce(typdefault, '')"
        "  || ' ' || coalesce((SELECT collname FROM pg_collation c WHERE c.oid = typcollation), '')"
        "  FROM pg_type WHERE typnamespace = 'public'::regnamespace AND typtype = 'd' ORDER BY 1",
        "SELECT contypid::regtype || ' ' || conname || ' ' || convalidated || ' ' || pg_get_constraintdef(oid)"
        "  FROM pg_constraint WHERE contypid <> 0 ORDER BY 1",
    };
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-l3-dom-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::vector<std::vector<std::string>> before;
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            for (const char* s: {
                     "CREATE TYPE mood AS ENUM ('sad', 'ok')",
                     "CREATE DOMAIN pos AS numeric(8, 2) DEFAULT 1 CHECK (VALUE > 0)",
                     "CREATE DOMAIN small AS pos CHECK (VALUE < 100)",
                     "CREATE DOMAIN nice AS mood NOT NULL DEFAULT 'ok'",
                     "CREATE DOMAIN code AS varchar(8) COLLATE \"C\" CHECK (VALUE ~ '^[a-z]+$')",
                     "ALTER DOMAIN pos ADD CONSTRAINT pos_even CHECK (VALUE <> 13) NOT VALID",
                     "ALTER DOMAIN small SET DEFAULT 5",
                     "ALTER DOMAIN code SET NOT NULL",
                     "ALTER DOMAIN code RENAME CONSTRAINT code_check TO code_lower",
                     "CREATE TABLE t (a small, b nice, c code)",
                     "INSERT INTO t (c) VALUES ('x')",
                 }) {
                INFO(s);
                CHECK(run(*db, s) == "ok");
            }
            for (const char* q: catalog) before.push_back(column_of(*db, q));
            REQUIRE(db->close());
        }
        auto db = Database::open(path.string(), kind);
        if (!db) FAIL(memoria::to_string(db.error()));
        for (size_t i = 0; i < std::size(catalog); i++) {
            INFO(catalog[i]);
            CHECK(column_of(*db, catalog[i]) == before[i]);
        }
        CHECK(column_of(*db, "SELECT a || ' ' || b || ' ' || c FROM t") == std::vector<std::string>{"5.00 ok x"});
        CHECK(run(*db, "INSERT INTO t (a, c) VALUES (100, 'y')") == "23514");
        CHECK(run(*db, "INSERT INTO t (a, c) VALUES (2, 'Y')") == "23514");
        CHECK(run(*db, "INSERT INTO t (a, c) VALUES (2, NULL)") == "23502");
        REQUIRE(db->close());
        std::filesystem::remove(path, ec);
    }
}

// S4b: a user function, a ::regclass relation, a user type in a stored expression by
// RID: a rename of it is followed in memory and after a reopen (PostgreSQL's by OID).
TEST_CASE("sql l3: S4b, renames followed by the expressions that name an object", "[sql][l3]")
{
    const char* exprs[] = {
        "SELECT adrelid::regclass || ' ' || adnum || ' ' || pg_get_expr(adbin, adrelid) FROM pg_attrdef ORDER BY 1",
        "SELECT conname || ' ' || pg_get_constraintdef(oid) FROM pg_constraint WHERE connamespace = 'public'::regnamespace ORDER BY 1",
        "SELECT indexname || ' ' || indexdef FROM pg_indexes WHERE schemaname = 'public' ORDER BY 1",
    };
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-l3-ren-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::vector<std::vector<std::string>> before;
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            for (const char* s: {
                     "CREATE FUNCTION two() RETURNS int LANGUAGE sql IMMUTABLE AS 'SELECT 2'",
                     "CREATE SCHEMA o",
                     "CREATE FUNCTION o.ten(x int) RETURNS int LANGUAGE sql IMMUTABLE AS 'SELECT x * 10'",
                     "CREATE TYPE mood AS ENUM ('sad', 'ok')",
                     "CREATE DOMAIN small AS int CHECK (VALUE < two() * 100)",
                     "CREATE TABLE r (id int)",
                     "CREATE TABLE t (a int DEFAULT two(), b small, c int GENERATED ALWAYS AS (a + o.ten(a)) STORED,"
                     "  m text DEFAULT ('ok'::mood)::text, CHECK (a < two() * 10), CHECK ('r'::regclass IS NOT NULL))",
                     "CREATE INDEX t_x ON t ((a + two())) WHERE a > o.ten(-1)",
                     "ALTER FUNCTION two() RENAME TO deux",
                     "ALTER FUNCTION o.ten(int) RENAME TO dix",
                     "ALTER TABLE r RENAME TO rr",
                 }) {
                INFO(s);
                CHECK(run(*db, s) == "ok");
            }
            for (const char* q: exprs) before.push_back(column_of(*db, q));
            // The expressions name the new names, and run.
            CHECK(std::ranges::any_of(before[0], [](const std::string& x) { return x.find("deux()") != std::string::npos; }));
            CHECK(std::ranges::any_of(before[0], [](const std::string& x) { return x.find("o.dix(a)") != std::string::npos; }));
            CHECK(std::ranges::any_of(before[1], [](const std::string& x) { return x.find("'rr'::regclass") != std::string::npos; }));
            CHECK(std::ranges::any_of(before[2], [](const std::string& x) { return x.find("deux()") != std::string::npos; }));
            CHECK(run(*db, "INSERT INTO t (b) VALUES (5)") == "ok");
            CHECK(run(*db, "INSERT INTO t (b) VALUES (6)") == "ok");
            CHECK(run(*db, "INSERT INTO t (a, b) VALUES (30, 6)") == "23514");
            CHECK(run(*db, "INSERT INTO t (b) VALUES (300)") == "23514");
            CHECK(column_of(*db, "SELECT a || ' ' || b || ' ' || c || ' ' || m FROM t ORDER BY b") == std::vector<std::string>{"2 5 22 ok", "2 6 22 ok"});
            before = {};
            for (const char* q: exprs) before.push_back(column_of(*db, q));
            REQUIRE(db->close());
        }
        auto db = Database::open(path.string(), kind);
        if (!db) FAIL(memoria::to_string(db.error()));
        for (size_t i = 0; i < std::size(exprs); i++) {
            INFO(exprs[i]);
            CHECK(column_of(*db, exprs[i]) == before[i]);
        }
        CHECK(run(*db, "INSERT INTO t (b) VALUES (7)") == "ok");
        CHECK(run(*db, "INSERT INTO t (a, b) VALUES (30, 7)") == "23514");
        CHECK(column_of(*db, "SELECT c FROM t WHERE b = 7") == std::vector<std::string>{"22"});
        REQUIRE(db->close());
        std::filesystem::remove(path, ec);
    }
}

// S6a (docs/sql-stored-expressions-design.md, D7, Q9): an error of evaluating a CHECK or a
// generated column carries the expression's source as its internal query, the failing
// node's place in it as its internal position (an operator's: its token, as PostgreSQL's),
// and the object in CONTEXT; no position in the statement. S6c: the source is the text as
// written, before and after a reopen (the definition from its tree then); after a rename
// of a column it names, the deparse with the name now (the text binds no more).
TEST_CASE("sql l3: S6a, a stored expression's errors placed in its source", "[sql][l3]")
{
    auto placed = [](Database& db, std::string_view sql) {
        auto r = db.exec(sql);
        if (r) return std::string("none");
        const auto& e = r.error();
        return std::format("{} | q={} | p={} | P={} | {}", sql_message(e), sql_internal_query(e), sql_internal_position(e),
                           sql_position(e), sql_context(e));
    };
    const char* dir = std::getenv("TMPDIR");
    const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-l3-s6a-{}.db", ::getpid());
    std::error_code ec;
    std::filesystem::remove(path, ec);
    for (int open = 0; open < 2; open++) {
        auto db = Database::open(path.string(), StoreKind::oltp);
        REQUIRE(db);
        if (open == 0) {
            CHECK(run(*db, "CREATE TABLE t (a int, b int CONSTRAINT pos CHECK (b > 0 AND 10 / (a - 1) < 100),"
                           " c int GENERATED ALWAYS AS (5 / (a - 2)) STORED)") == "ok");
        }
        INFO(open);
        CHECK(placed(*db, "INSERT INTO t (a, b) VALUES (1, 5)") ==
              "division by zero | q=b > 0 AND 10 / (a - 1) < 100 | p=14 | P=0 | check constraint \"pos\" of relation \"t\"");
        CHECK(placed(*db, "INSERT INTO t (a, b) VALUES (2, 5)") ==
              "division by zero | q=5 / (a - 2) | p=3 | P=0 | generation expression of column \"c\" of relation \"t\"");
        CHECK(placed(*db, "INSERT INTO t (a, b) VALUES (3, 5)") == "none");
        CHECK(placed(*db, "UPDATE t SET a = 1 WHERE a = 3") ==
              "division by zero | q=b > 0 AND 10 / (a - 1) < 100 | p=14 | P=0 | check constraint \"pos\" of relation \"t\"");
        CHECK(placed(*db, "DELETE FROM t WHERE a = 3") == "none");
        REQUIRE(db->close());
    }
    for (int open = 0; open < 2; open++) {
        auto db = Database::open(path.string(), StoreKind::oltp);
        REQUIRE(db);
        if (open == 0) { CHECK(run(*db, "ALTER TABLE t RENAME COLUMN a TO aa") == "ok"); }
        INFO(open);
        CHECK(placed(*db, "INSERT INTO t (aa, b) VALUES (1, 5)") ==
              "division by zero | q=((b > 0) AND ((10 / (aa - 1)) < 100)) | p=19 | P=0 | check constraint \"pos\" of relation \"t\"");
        REQUIRE(db->close());
    }
    std::filesystem::remove(path, ec);
}

TEST_CASE("sql l3: S6a, an index expression's errors placed in its source", "[sql][l3]")
{
    auto db = Database::open();
    REQUIRE(db);
    auto placed = [&](std::string_view sql) {
        auto r = db->exec(sql);
        if (r) return std::string("none");
        const auto& e = r.error();
        return std::format("{} | q={} | p={} | {}", sql_message(e), sql_internal_query(e), sql_internal_position(e), sql_context(e));
    };
    CHECK(run(*db, "CREATE TABLE t (a int, b int)") == "ok");
    CHECK(run(*db, "CREATE INDEX t_x ON t ((b / a)) WHERE 100 / (b - 7) > 0") == "ok");
    CHECK(placed("INSERT INTO t VALUES (0, 8)") == "division by zero | q=b / a | p=3 | expression of index \"t_x\"");
    CHECK(placed("INSERT INTO t VALUES (1, 7)") == "division by zero | q=100 / (b - 7) > 0 | p=5 | predicate of index \"t_x\"");
    CHECK(placed("INSERT INTO t VALUES (1, 1)") == "none");
}

// S4c (D8): a store of another catalog format is refused at its open, by its number, with
// what to do; one made by this build reads after an open as before it
// (tests/unit/data/sql/catalog_reopen.sql: each kind of stored expression).
#include <fstream>
#include <sstream>

namespace {

std::string catalog_reopen_answers(Database& db)
{
    std::ifstream qs(MEMORIA_UNIT_DATA_DIR "/sql/catalog_reopen_queries.sql");
    REQUIRE(qs);
    std::string out, q;
    while (std::getline(qs, q)) {
        out += "## " + q + "\n";
        auto st = db.prepare(q);
        if (!st) FAIL(q + ": " + sql_message(st.error()));
        while (true) {
            auto more = st->step();
            if (!more) FAIL(q + ": " + sql_message(more.error()));
            if (!*more) break;
            for (size_t i = 0; i < st->column_count(); i++) {
                out += (i ? "|" : "") + (st->column(i).null ? std::string() : format(st->column(i)).value_or("?"));
            }
            out += "\n";
        }
    }
    return out;
}

std::string file_text(const std::string& name)
{
    std::ifstream f(MEMORIA_UNIT_DATA_DIR "/sql/" + name);
    REQUIRE(f);
    std::stringstream b;
    b << f.rdbuf();
    return b.str();
}

std::filesystem::path scratch_store(std::string_view name)
{
    const char* dir = std::getenv("TMPDIR");
    const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-l3-{}-{}.db", name, ::getpid());
    std::error_code ec;
    std::filesystem::remove(path, ec);
    return path;
}

}   // namespace

TEST_CASE("sql l3: S4c, a store of an older catalog format is refused", "[sql][l3]")
{
    for (int format: {1, 2}) {
        const auto path = scratch_store(std::format("old{}", format));
        std::filesystem::copy_file(std::format("{}/sql/catalog_format_{}.db", MEMORIA_UNIT_DATA_DIR, format), path);
        const auto size = std::filesystem::file_size(path);
        for (int i = 0; i < 2; i++) {   // refused, not changed
            auto db = Database::open(path.string());
            REQUIRE_FALSE(db);
            const std::string what = memoria::describe(db.error());
            INFO(what);
            CHECK(what.find(std::format("the database's SQL catalog is format {}, made by an older build of Memoria: this build reads format 9 only. "
                                        "To keep its data, dump it with pg_dump from the build that made it and restore it into a new database",
                                        format)) != std::string::npos);
        }
        CHECK(std::filesystem::file_size(path) == size);
        std::filesystem::remove(path);
    }
}

TEST_CASE("sql l3: S4c, a store reads after an open as before it", "[sql][l3]")
{
    const std::string expected = file_text("catalog_reopen.expected");
    const auto path = scratch_store("reopen");
    {
        auto db = Database::open(path.string());
        REQUIRE(db);
        REQUIRE(run(*db, file_text("catalog_reopen.sql")) == "ok");
        CHECK(catalog_reopen_answers(*db) == expected);
        REQUIRE(db->close());
    }
    {
        auto db = Database::open(path.string());
        REQUIRE(db);
        CHECK(catalog_reopen_answers(*db) == expected);
        // Its CHECKs, defaults, generated column, domain, partitions, trigger run.
        CHECK(run(*db, "INSERT INTO t (a, bb, d) VALUES (3, 'z', -1)") == "23514");
        CHECK(run(*db, "INSERT INTO t (a, bb) VALUES (0, 'z')") == "23514");
        CHECK(run(*db, "INSERT INTO p VALUES (13, 'x')") == "23514");
        CHECK(run(*db, "INSERT INTO p VALUES (150, NULL)") == "23514");
        CHECK(run(*db, "INSERT INTO t (a, bb) VALUES (7, 'y')") == "ok");
        CHECK(run(*db, "DELETE FROM t WHERE a = 7") == "ok");
        CHECK(catalog_reopen_answers(*db) == expected);
        // A table altered, a function renamed (S4b), read again.
        CHECK(run(*db, "ALTER TABLE t ADD COLUMN e int DEFAULT 3 CHECK (e < 10)") == "ok");
        CHECK(run(*db, "ALTER FUNCTION s.twice(int) RENAME TO double") == "ok");
        REQUIRE(db->close());
    }
    {
        auto db = Database::open(path.string());
        REQUIRE(db);
        CHECK(run(*db, "INSERT INTO t (bb) VALUES ('w')") == "ok");
        CHECK(column_of(*db, "SELECT a || ',' || e FROM t WHERE bb = 'w'") == std::vector<std::string>{"42,3"});
        CHECK(column_of(*db, "SELECT pg_get_expr(adbin, adrelid) FROM pg_attrdef WHERE adrelid = 't'::regclass AND adnum = 2")
              == std::vector<std::string>{"s.double(21)"});
        CHECK(run(*db, "INSERT INTO t (bb, e) VALUES ('v', 10)") == "23514");
        REQUIRE(db->close());
    }
    std::filesystem::remove(path);
}

// A whole row (t, t.*: attnum 0) in a CHECK, an index's key and predicate, a trigger's WHEN
// and a policy (in its subquery too), tableoid (-6) in a policy: held by the definition, so read after an open and after the
// table's rename.
TEST_CASE("sql l3: a stored expression's whole row and tableoid", "[sql][l3]")
{
    const auto path = scratch_store("wholerow");
    const std::string checks = "SELECT pg_get_constraintdef(oid) FROM pg_constraint WHERE contype = 'c' ORDER BY conname";
    const std::string policy = "SELECT qual FROM pg_policies";
    {
        auto db = Database::open(path.string());
        REQUIRE(db);
        CHECK(run(*db, "CREATE TABLE t (a int, b text, CONSTRAINT c1 CHECK (row_to_json(t)->>'a' <> '5'), "
                       "CONSTRAINT c2 CHECK (row_to_json(t.*)->>'b' <> 'x'), "
                       "CONSTRAINT c3 CHECK (t IS DISTINCT FROM NULL))") == "ok");
        CHECK(run(*db, "CREATE INDEX t_i ON t ((row_to_json(t)->>'b')) WHERE t IS NOT NULL") == "ok");
        CHECK(run(*db, "CREATE TABLE log (n int)") == "ok");
        CHECK(run(*db, "CREATE FUNCTION tf() RETURNS trigger LANGUAGE plpgsql AS 'begin insert into log values (new.a); return new; end'") == "ok");
        CHECK(run(*db, "CREATE TRIGGER tr BEFORE UPDATE ON t FOR EACH ROW WHEN (OLD.* IS DISTINCT FROM NEW.*) EXECUTE FUNCTION tf()") == "ok");
        CHECK(run(*db, "CREATE TRIGGER tr2 AFTER UPDATE ON t FOR EACH ROW WHEN (OLD IS NULL) EXECUTE FUNCTION tf()") == "ok");
        CHECK(run(*db, "CREATE POLICY pol ON t USING (tableoid > 0 AND EXISTS (SELECT 1 FROM log WHERE n = t.a AND t IS NOT NULL AND t.tableoid > 0))") == "ok");
        CHECK(run(*db, "INSERT INTO t VALUES (1, 'y')") == "ok");
        CHECK(run(*db, "INSERT INTO t VALUES (5, 'y')") == "23514");
        CHECK(run(*db, "ALTER TABLE t RENAME TO u") == "ok");
        CHECK(run(*db, "INSERT INTO u VALUES (5, 'y')") == "23514");
        CHECK(run(*db, "INSERT INTO u VALUES (2, 'x')") == "23514");
        CHECK(column_of(*db, checks)[1].find("u.*") != std::string::npos);
        CHECK(column_of(*db, policy)[0].find("u.*") != std::string::npos);
        REQUIRE(db->close());
    }
    {
        auto db = Database::open(path.string());
        REQUIRE(db);
        CHECK(column_of(*db, checks)[0].find("u.*") != std::string::npos);
        CHECK(column_of(*db, policy)[0].find("u.*") != std::string::npos);
        CHECK(run(*db, "ALTER TABLE u RENAME COLUMN a TO a2") == "ok");
        CHECK(column_of(*db, policy)[0].find("u.a2") != std::string::npos);
        CHECK(run(*db, "ALTER TABLE u RENAME COLUMN a2 TO a") == "ok");
        CHECK(run(*db, "INSERT INTO u VALUES (5, 'y')") == "23514");
        CHECK(run(*db, "INSERT INTO u VALUES (2, 'x')") == "23514");
        CHECK(run(*db, "INSERT INTO u VALUES (3, 'z')") == "ok");
        CHECK(run(*db, "UPDATE u SET a = a WHERE a = 1") == "ok");
        CHECK(column_of(*db, "SELECT count(*)::text FROM log") == std::vector<std::string>{"0"});
        CHECK(run(*db, "UPDATE u SET a = 7 WHERE a = 1") == "ok");
        CHECK(column_of(*db, "SELECT n::text FROM log") == std::vector<std::string>{"7"});
        CHECK(column_of(*db, "SELECT a::text FROM u WHERE row_to_json(u)->>'b' = 'z' AND u IS NOT NULL") == std::vector<std::string>{"3"});
        REQUIRE(db->close());
    }
    std::filesystem::remove(path);
}

TEST_CASE("sql l3: S6b, a DEFAULT's errors placed in its source", "[sql][l3]")
{
    auto db = Database::open();
    REQUIRE(db);
    auto placed = [&](std::string_view sql) {
        auto r = db->exec(sql);
        if (r) return std::string("none");
        const auto& e = r.error();
        return std::format("{} | q={} | p={} | {}", sql_message(e), sql_internal_query(e), sql_internal_position(e), sql_context(e));
    };
    CHECK(run(*db, "CREATE TABLE t (a int PRIMARY KEY, b int DEFAULT 10 / (2 - 2), c int)") == "ok");
    CHECK(run(*db, "INSERT INTO t VALUES (1, 1, 1)") == "ok");
    const std::string b = "division by zero | q=10 / (2 - 2) | p=4 | default value of column \"b\" of relation \"t\"";
    CHECK(placed("INSERT INTO t (a) VALUES (2)") == b);                  // a column not given
    CHECK(placed("INSERT INTO t VALUES (2, DEFAULT, 2)") == b);          // DEFAULT in VALUES
    CHECK(placed("INSERT INTO t (a) SELECT 2") == b);                    // a query's rows
    CHECK(placed("UPDATE t SET b = DEFAULT") == b);                      // SET ... = DEFAULT
    CHECK(placed("INSERT INTO t VALUES (1, 1, 1) ON CONFLICT (a) DO UPDATE SET b = DEFAULT") == b);
    // A value of the statement's own: no definition's place.
    CHECK(placed("UPDATE t SET c = 1 / 0") == "division by zero | q= | p=0 | ");
    CHECK(placed("INSERT INTO t VALUES (2, 1, 1)") == "none");
}

// S4d: a partition's own options (a DEFAULT and a CHECK calling a function, a NOT NULL, a
// DEFAULT NULL over its parent's) and a sub-partitioned one's key are its table's, by RID:
// a function renamed, then an ALTER of the parent (which makes its partitions again) keeps
// them, in the session and after an open; its bound is its definition's.
TEST_CASE("sql l3: S4d, a partition's bound and own options in its definition", "[sql][l3]")
{
    for (StoreKind kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-l3-s4d-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        const std::vector<std::string> bounds{"p1|FOR VALUES IN (1)", "p2|FOR VALUES IN (2)", "p21|FOR VALUES FROM (MINVALUE) TO (100)",
                                              "p3|FOR VALUES IN (3)", "pd|DEFAULT"};
        const std::string bound_q = "SELECT relname || '|' || pg_get_expr(relpartbound, oid) FROM pg_class WHERE relispartition ORDER BY relname";
        const std::string rows_q = "SELECT tableoid::regclass || '|' || a || '|' || coalesce(b::text, '-') FROM p ORDER BY 1";
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            CHECK(run(*db, "CREATE FUNCTION d() RETURNS int LANGUAGE sql IMMUTABLE RETURN 7") == "ok");
            CHECK(run(*db, "CREATE FUNCTION f(int) RETURNS int LANGUAGE sql IMMUTABLE RETURN $1 * 2") == "ok");
            CHECK(run(*db, "CREATE TABLE p (a int, b int DEFAULT 4, c text) PARTITION BY LIST (a)") == "ok");
            CHECK(run(*db, "CREATE TABLE p1 PARTITION OF p (b DEFAULT d(), c NOT NULL, CONSTRAINT k CHECK (b < d() * 10)) FOR VALUES IN (1)") == "ok");
            CHECK(run(*db, "CREATE TABLE p2 PARTITION OF p FOR VALUES IN (2) PARTITION BY RANGE ((f(b)))") == "ok");
            CHECK(run(*db, "CREATE TABLE p21 PARTITION OF p2 FOR VALUES FROM (MINVALUE) TO (100)") == "ok");
            CHECK(run(*db, "CREATE TABLE p3 PARTITION OF p FOR VALUES IN (3)") == "ok");
            CHECK(run(*db, "ALTER TABLE p3 ALTER COLUMN b DROP DEFAULT") == "ok");
            CHECK(run(*db, "CREATE TABLE pd PARTITION OF p DEFAULT") == "ok");
            CHECK(run(*db, "ALTER FUNCTION d RENAME TO d2") == "ok");
            CHECK(run(*db, "ALTER FUNCTION f RENAME TO f2") == "ok");
            // The partitions made again from their tables, not from the SQL naming d and f.
            CHECK(run(*db, "ALTER TABLE p ADD COLUMN z int") == "ok");
            CHECK(run(*db, "INSERT INTO p1 (a, c) VALUES (1, 'x')") == "ok");
            CHECK(run(*db, "INSERT INTO p1 (a) VALUES (1)") == "23502");
            CHECK(run(*db, "INSERT INTO p1 (a, b, c) VALUES (1, 70, 'x')") == "23514");
            CHECK(run(*db, "INSERT INTO p2 (a, b) VALUES (2, 10)") == "ok");
            CHECK(run(*db, "INSERT INTO p2 (a, b) VALUES (2, 60)") == "23514");   // f2(60) = 120: no partition
            CHECK(run(*db, "INSERT INTO p3 (a) VALUES (3)") == "ok");
            CHECK(column_of(*db, rows_q) == std::vector<std::string>{"p1|1|7", "p21|2|10", "p3|3|-"});
            CHECK(column_of(*db, bound_q) == bounds);
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            CHECK(column_of(*db, bound_q) == bounds);
            CHECK(column_of(*db, "SELECT conname || '|' || conislocal || '|' || pg_get_constraintdef(oid) FROM pg_constraint "
                                 "WHERE conrelid = 'p1'::regclass ORDER BY 1")
                  == std::vector<std::string>{"k|true|CHECK ((b < (d2() * 10)))", "p1_c_not_null|true|NOT NULL c"});
            CHECK(run(*db, "ALTER TABLE p ADD COLUMN w int") == "ok");
            CHECK(run(*db, "INSERT INTO p1 (a, c) VALUES (1, 'y')") == "ok");
            CHECK(run(*db, "INSERT INTO p1 (a, b, c) VALUES (1, 70, 'x')") == "23514");
            CHECK(run(*db, "INSERT INTO p3 (a) VALUES (3)") == "ok");
            CHECK(run(*db, "INSERT INTO p2 (a, b) VALUES (2, 20)") == "ok");
            CHECK(column_of(*db, rows_q) == std::vector<std::string>{"p1|1|7", "p1|1|7", "p21|2|10", "p21|2|20", "p3|3|-", "p3|3|-"});
            REQUIRE(db->close());
        }
        std::filesystem::remove(path, ec);
    }
}

// S6b2: a domain CHECK's errors (a value's coercion: a cast, an INSERT's value, an array's
// elements; a column's check in UPDATE) and a partition key's in the routing, placed in
// their sources, before and after an open; a CHECK false is unplaced.
TEST_CASE("sql l3: S6b2, a domain CHECK's and a partition key's errors placed", "[sql][l3]")
{
    const char* dir = std::getenv("TMPDIR");
    const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-l3-s6b2-{}.db", ::getpid());
    std::error_code ec;
    std::filesystem::remove(path, ec);
    const std::string c1 = "division by zero | q=100 / (VALUE - 7) > 0 | p=5 | check constraint \"c1\" of domain \"dd\"";
    const std::string c0 = "division by zero | q=10 / (VALUE - 5) <> 99 | p=4 | check constraint \"c0\" of domain \"d0\"";
    const std::string pk = "division by zero | q=100 / (a - 7) | p=5 | partition key expression of relation \"p\"";
    for (int round = 0; round < 2; round++) {
        auto db = Database::open(path.string());
        REQUIRE(db);
        auto placed = [&](std::string_view sql) {
            auto r = db->exec(sql);
            if (r) return std::string("none");
            const auto& e = r.error();
            return std::format("{} | q={} | p={} | {}", sql_message(e), sql_internal_query(e), sql_internal_position(e), sql_context(e));
        };
        if (round == 0) {
            CHECK(run(*db, "CREATE DOMAIN d0 AS int CONSTRAINT c0 CHECK (10 / (VALUE - 5) <> 99)") == "ok");
            CHECK(run(*db, "CREATE DOMAIN dd AS d0 CONSTRAINT c1 CHECK (100 / (VALUE - 7) > 0)") == "ok");
            CHECK(run(*db, "CREATE TABLE t (a dd, b dd[])") == "ok");
            CHECK(run(*db, "CREATE TABLE p (a int) PARTITION BY RANGE ((100 / (a - 7)))") == "ok");
            CHECK(run(*db, "CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (MINVALUE) TO (MAXVALUE)") == "ok");
            CHECK(run(*db, "INSERT INTO t (a) VALUES (8)") == "ok");
        }
        CHECK(placed("SELECT 7::dd") == c1);                          // a cast
        CHECK(placed("SELECT 5::dd") == c0);                          // the domain it is over's
        CHECK(placed("INSERT INTO t (a) VALUES (7)") == c1);          // an INSERT's value
        CHECK(placed("INSERT INTO t (b) VALUES (ARRAY[8, 7])") == c1); // an array's element
        CHECK(placed("UPDATE t SET a = 7") == c1);
        CHECK(placed("INSERT INTO p VALUES (7)") == pk);              // the routing
        CHECK(placed("INSERT INTO p VALUES (8)") == "none");
        CHECK(placed("INSERT INTO t (a) VALUES (-1)") == "value for domain dd violates check constraint \"c1\" | q= | p=0 | ");
        REQUIRE(db->close());
    }
    std::filesystem::remove(path, ec);
}

// S8 (docs/sql-stored-expressions-design.md): a stored definition means the same under any
// search path, after a rename and an open too; the same against PostgreSQL:
// tests/pgdiff/inputs/stored_names.sql.
TEST_CASE("sql l3: S8, stored names mean the same under any search path", "[sql][l3]")
{
    using Rows = std::vector<std::string>;
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-l3-names-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        // Each kind of definition used, by paths that find none of its names.
        auto use = [&](Database& db, int k) {
            for (const char* p: {"w", "", "public"}) {
                INFO("search_path " << p << ", " << k);
                REQUIRE(run(db, std::format("SET search_path TO '{}'", p)) == "ok");
                CHECK(run(db, "DELETE FROM w.t") == "ok");
                CHECK(run(db, "INSERT INTO w.t DEFAULT VALUES") == "ok");
                CHECK(column_of(db, "SELECT b || ',' || c || ',' || d || ',' || e || ',' || g || ',' || (a > 0) FROM w.t") == Rows{"2,3,red,int,102,true"});
                CHECK(run(db, "INSERT INTO w.t (b) VALUES (-1)") == "23514");
                CHECK(run(db, "INSERT INTO w.t (b) VALUES (7), (7)") == "23505");
                CHECK(run(db, "INSERT INTO w.p VALUES (1), (60)") == "ok");
                CHECK(column_of(db, "SELECT 1::w.dom") == Rows{"1"});
                CHECK(run(db, "SELECT (-1)::w.dom") == "23514");
                CHECK(column_of(db, "SELECT x || ',' || m || ',' || r FROM w.v") == Rows{"4,red,true"});
                CHECK(column_of(db, "SELECT w.f()") == Rows{"8"});
                CHECK(column_of(db, "SELECT w.d()") == Rows{"10"});
                CHECK(run(db, "DELETE FROM w.lk") == "ok");
                CHECK(run(db, "INSERT INTO w.lk (b) VALUES (5)") == "ok");
            }
            REQUIRE(run(db, "SET search_path TO public") == "ok");
        };
        const char* shown =
            "SELECT pg_get_expr(adbin, adrelid) FROM pg_attrdef WHERE adrelid = 'w.t'::regclass"
            " UNION ALL SELECT pg_get_constraintdef(oid) FROM pg_constraint WHERE contype = 'c'"
            " UNION ALL SELECT pg_get_triggerdef(oid) FROM pg_trigger"
            " UNION ALL SELECT indexdef FROM pg_indexes WHERE tablename IN ('t', 'lk')"
            " UNION ALL SELECT pg_get_viewdef('w.v'::regclass)"
            " UNION ALL SELECT pg_get_partkeydef('w.p'::regclass)"
            " UNION ALL SELECT pg_get_function_arguments('w.d'::regproc) ORDER BY 1";
        Rows before;
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            for (const char* s: {
                     "CREATE SCHEMA z",
                     "CREATE SCHEMA w",
                     "SET search_path TO z, public",
                     "CREATE SEQUENCE s",
                     "CREATE FUNCTION zf(int) RETURNS int IMMUTABLE LANGUAGE sql AS 'SELECT $1 * 2'",
                     "CREATE FUNCTION public.pf(int) RETURNS int IMMUTABLE LANGUAGE sql AS 'SELECT $1 + 2'",
                     // One name of two schemas, chosen by the argument.
                     "CREATE FUNCTION ov(text) RETURNS text IMMUTABLE LANGUAGE sql AS $$SELECT 'text'$$",
                     "CREATE FUNCTION public.ov(int) RETURNS text IMMUTABLE LANGUAGE sql AS $$SELECT 'int'$$",
                     "CREATE TYPE color AS ENUM ('red', 'blue')",
                     "CREATE TABLE w.t (a int DEFAULT nextval('s'), b int DEFAULT zf(1), c int DEFAULT pf(1), d color DEFAULT 'red'::color,"
                     "  e text DEFAULT ov(1), f text DEFAULT ov('x'::text), g int GENERATED ALWAYS AS (pf(b * 50)) STORED,"
                     "  CHECK (zf(b) > 0), CHECK ('s'::regclass IS NOT NULL))",
                     "CREATE UNIQUE INDEX t_i ON w.t (zf(b)) WHERE pf(b) > 0",
                     "CREATE FUNCTION w.tf() RETURNS trigger LANGUAGE plpgsql AS 'BEGIN RETURN NEW; END'",
                     "CREATE TRIGGER tr BEFORE INSERT ON w.t FOR EACH ROW WHEN (zf(NEW.b) > 0 AND NEW.d = 'red'::color) EXECUTE FUNCTION w.tf()",
                     "CREATE TABLE w.p (a int) PARTITION BY RANGE (zf(a))",
                     "CREATE TABLE w.p1 PARTITION OF w.p FOR VALUES FROM (0) TO (100)",
                     "CREATE TABLE w.p2 PARTITION OF w.p FOR VALUES FROM (100) TO (1000)",
                     "CREATE DOMAIN w.dom AS int DEFAULT nextval('s') CHECK (zf(VALUE) > 0)",
                     "CREATE VIEW w.v AS SELECT zf(2) AS x, 'red'::color AS m, 's'::regclass::oid::bigint > 0 AS r",
                     "CREATE FUNCTION w.f() RETURNS bigint LANGUAGE sql RETURN zf(4) + 0 * nextval('s')",
                     "CREATE FUNCTION w.d(x int DEFAULT zf(5)) RETURNS int LANGUAGE sql AS 'SELECT x'",
                     "CREATE TABLE w.lk (LIKE w.t INCLUDING ALL)",
                 }) {
                INFO(s);
                CHECK(run(*db, s) == "ok");
            }
            use(*db, 0);
            before = column_of(*db, shown);
            // Every name of z is written with it, public's are bare while the path has it.
            for (const auto& x: before) {
                INFO(x);
                CHECK(x.find("public.pf") == std::string::npos);
                for (const char* n: {"zf(", "color", "s'::regclass"}) {
                    for (size_t at = 0; (at = x.find(n, at)) != std::string::npos; at++) {
                        CHECK((at >= 2 && x.compare(at - 2, 2, "z.") == 0));
                    }
                }
            }
            REQUIRE(db->close());
        }
        {
            auto db = Database::open(path.string(), kind);
            if (!db) FAIL(memoria::to_string(db.error()));
            CHECK(column_of(*db, shown) == before);
            use(*db, 1);
            for (const char* s: {"ALTER SEQUENCE z.s RENAME TO s2", "ALTER FUNCTION public.pf(int) RENAME TO pf2"}) {
                INFO(s);
                CHECK(run(*db, s) == "ok");
            }
            use(*db, 2);
            before = column_of(*db, shown);
            CHECK(std::ranges::any_of(before, [](const std::string& x) { return x == "nextval('z.s2'::regclass)"; }));
            CHECK(std::ranges::any_of(before, [](const std::string& x) { return x == "pf2(1)"; }));
            REQUIRE(db->close());
        }
        auto db = Database::open(path.string(), kind);
        if (!db) FAIL(memoria::to_string(db.error()));
        CHECK(column_of(*db, shown) == before);
        use(*db, 3);
        REQUIRE(db->close());
        std::filesystem::remove(path, ec);
    }
}

TEST_CASE("sql l3: S9, stored calls follow their functions, and DROP sees what names an object", "[sql][l3]")
{
    using Rows = std::vector<std::string>;
    struct Flag {   // the laws: a definition's names are its Depends keys, its calls its binding's
        Flag() { Binder::check_resolutions = true; }
        ~Flag() { Binder::check_resolutions = false; }
    } flag;
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-l3-deps-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        auto opened = [&] {
            auto db = Database::open(path.string(), kind);
            if (!db) FAIL(memoria::to_string(db.error()));
            return db;
        };
        auto use = [&](Database& db) {
            CHECK(run(db, "DELETE FROM r") == "ok");
            CHECK(run(db, "INSERT INTO r (a) VALUES (1)") == "ok");
            CHECK(column_of(db, "SELECT concat_ws(',', a, b, c, e, h, o) FROM r") == Rows{"1,3,5,2,2,big"});
            CHECK(run(db, "INSERT INTO r (a) VALUES (-20)") == "23514");
            CHECK(run(db, "INSERT INTO r (a, b) VALUES (1, 5)") == "23505");
            CHECK(run(db, "SELECT (-1)::dm") == "23514");
            CHECK(run(db, "SELECT 1::dm") == "ok");
        };
        {
            auto db = opened();
            for (const char* s: {
                     "CREATE SEQUENCE s",
                     "CREATE FUNCTION f(int) RETURNS int IMMUTABLE LANGUAGE sql AS 'SELECT $1 * 2'",
                     "CREATE FUNCTION f(text) RETURNS text IMMUTABLE LANGUAGE sql AS 'SELECT $1'",
                     "CREATE FUNCTION d(int, int DEFAULT 10) RETURNS int IMMUTABLE LANGUAGE sql AS 'SELECT $1 + $2'",
                     "CREATE FUNCTION v(VARIADIC int[]) RETURNS int IMMUTABLE LANGUAGE sql AS 'SELECT array_length($1, 1)'",
                     "CREATE FUNCTION an(anyelement) RETURNS anyelement IMMUTABLE LANGUAGE sql AS 'SELECT $1'",
                     "CREATE FUNCTION nm(a int, b int) RETURNS int IMMUTABLE LANGUAGE sql AS 'SELECT a - b'",
                     "CREATE FUNCTION o(bigint) RETURNS text IMMUTABLE LANGUAGE sql AS $$SELECT 'big'$$",
                     "CREATE FUNCTION tf() RETURNS trigger LANGUAGE plpgsql AS 'BEGIN RETURN NEW; END'",
                     "CREATE TABLE r (a int CHECK (d(a) > 0), b int DEFAULT v(1, 2, 3), c int DEFAULT an(5), e int DEFAULT nm(b => 1, a => 3),"
                     "  h int GENERATED ALWAYS AS (f(a)) STORED, o text DEFAULT o(1))",
                     "CREATE UNIQUE INDEX r_i ON r (d(a, 1)) WHERE f(a) > 0",
                     "CREATE TRIGGER r_t BEFORE INSERT ON r FOR EACH ROW WHEN (f(NEW.a) > 0) EXECUTE FUNCTION tf()",
                     "CREATE DOMAIN dm AS int CHECK (f(VALUE) > 0)",
                     "CREATE FUNCTION o(int) RETURNS text IMMUTABLE LANGUAGE sql AS $$SELECT 'int'$$",   // takes no stored call over
                     "CREATE VIEW sv AS SELECT 's'::regclass AS r",
                     "CREATE TABLE sq (a int CHECK (a <> 's'::regclass::oid::int))",
                 }) {
                INFO(s);
                CHECK(run(*db, s) == "ok");
            }
            use(*db);
            for (const char* s: {"ALTER FUNCTION f(int) RENAME TO f2", "ALTER FUNCTION d(int, int) RENAME TO d2", "ALTER FUNCTION v(int[]) RENAME TO v2",
                                 "ALTER FUNCTION an(anyelement) RENAME TO an2", "ALTER FUNCTION nm(int, int) RENAME TO nm2",
                                 "ALTER FUNCTION o(bigint) RENAME TO o2"}) {
                INFO(s);
                CHECK(run(*db, s) == "ok");
            }
            use(*db);
            REQUIRE(db->close());
        }
        {   // The names, and what names an object, are the store's.
            auto db = opened();
            use(*db);
            CHECK(column_of(*db, "SELECT pg_get_expr(adbin, adrelid) FROM pg_attrdef WHERE adrelid = 'r'::regclass ORDER BY adnum")
                  == Rows{"v2(1, 2, 3)", "an2(5)", "nm2(b => 1, a => 3)", "f2(a)", "o2(1)"});
            for (const char* s: {"DROP FUNCTION f2(int)", "DROP FUNCTION d2(int, int)", "DROP FUNCTION v2(int[])", "DROP FUNCTION an2(anyelement)",
                                 "DROP FUNCTION nm2(int, int)", "DROP FUNCTION o2(bigint)", "DROP FUNCTION tf()", "DROP SEQUENCE s"}) {
                INFO(s);
                CHECK(run(*db, s) == "2BP01");
            }
            CHECK(run(*db, "DROP FUNCTION f(text)") == "ok");
            CHECK(run(*db, "DROP FUNCTION o(int)") == "ok");
            use(*db);
            CHECK(run(*db, "DROP FUNCTION f2(int) CASCADE") == "ok");
            CHECK(run(*db, "DROP SEQUENCE s CASCADE") == "ok");
            REQUIRE(db->close());
        }
        auto db = opened();
        // The generated column, the index, the trigger, the domain's CHECK, the view and the table's CHECK went; the domain did not.
        CHECK(column_of(*db, "SELECT attname FROM pg_attribute WHERE attrelid = 'r'::regclass AND attnum > 0 AND NOT attisdropped ORDER BY attnum")
              == Rows{"a", "b", "c", "e", "o"});
        CHECK(column_of(*db, "SELECT count(*) FROM pg_index WHERE indrelid = 'r'::regclass") == Rows{"0"});
        CHECK(column_of(*db, "SELECT count(*) FROM pg_trigger") == Rows{"0"});
        CHECK(run(*db, "SELECT (-1)::dm") == "ok");
        CHECK(run(*db, "SELECT * FROM sv") == "42P01");
        CHECK(column_of(*db, "SELECT count(*) FROM pg_constraint WHERE conrelid = 'sq'::regclass AND contype = 'c'") == Rows{"0"});
        CHECK(run(*db, "INSERT INTO r (a) VALUES (3)") == "ok");
        REQUIRE(db->close());
        std::filesystem::remove(path, ec);
    }
}

// S9c (docs/sql-stored-queries-design.md, Q13): an SQL-standard body's statements that write
// are trees too: they mean the same under any search path, follow renames, are read again at
// an open, and are what a DROP sees. The laws: each binds as its query and its printed text
// makes the same tree.
TEST_CASE("sql l3: S9c, SQL-standard bodies that write", "[sql][l3]")
{
    using Rows = std::vector<std::string>;
    struct Flag {
        Flag() { Binder::check_resolutions = true; }
        ~Flag() { Binder::check_resolutions = false; }
    } flag;
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-l3-bodies-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        auto opened = [&] {
            auto db = Database::open(path.string(), kind);
            if (!db) FAIL(memoria::to_string(db.error()));
            return db;
        };
        // Each body does the same whatever the caller's path and its objects' names are now.
        auto use = [&](Database& db, const char* t, const char* b) {
            CHECK(run(db, "SET search_path TO other") == "ok");
            CHECK(run(db, std::format("DELETE FROM public.{}", t)) == "ok");
            CHECK(run(db, "DELETE FROM public.l") == "ok");
            CHECK(run(db, "SELECT public.ins(1); SELECT public.ins(1); SELECT public.ins(2)") == "ok");
            CHECK(column_of(db, std::format("SELECT concat_ws(',', a, {0}, array_to_string(d, '/'), (c).f) FROM public.{1} ORDER BY a", b, t))
                  == Rows{"1,n+n,1/2,5", "2,n,1/2,5"});
            CHECK(column_of(db, "SELECT public.cte(1)") == Rows{"1"});
            CHECK(run(db, "SELECT public.upd(1)") == "ok");
            CHECK(column_of(db, std::format("SELECT concat_ws(',', {0}, array_to_string(d, '/'), (c).f, (c).g) FROM public.{1} WHERE a = 1", b, t))
                  == Rows{"two,1/9,7,G"});
            CHECK(run(db, "SELECT public.mrg()") == "ok");
            CHECK(column_of(db, std::format("SELECT concat_ws(',', a, {0}) FROM public.{1} ORDER BY a", b, t)) == Rows{"1,m", "2,alone"});
            CHECK(run(db, "CALL public.del(1)") == "ok");
            CHECK(column_of(db, "SELECT public.vw(5)") == Rows{"vw"});
            CHECK(run(db, "SELECT public.two(9)") == "ok");
            CHECK(column_of(db, std::format("SELECT a::text FROM public.{} ORDER BY a", t)) == Rows{"2"});
            CHECK(run(db, "RESET search_path") == "ok");
        };
        {
            auto db = opened();
            for (const char* s: {
                     "CREATE SCHEMA other",
                     "CREATE TYPE ct AS (f int, g text)",
                     "CREATE TABLE t (a int PRIMARY KEY, b text, d int[] DEFAULT '{1,2}', c ct, CONSTRAINT t_u UNIQUE (b, a))",
                     "CREATE TABLE l (a int)",
                     "CREATE TABLE other.t (x int)",
                     "CREATE TABLE other.l (x int)",
                     "CREATE FUNCTION ins(x int) RETURNS int LANGUAGE sql BEGIN ATOMIC"
                     "  INSERT INTO t (a, b, c.f) VALUES (x, 'n', 5) ON CONFLICT (a) DO UPDATE SET b = t.b || '+' || excluded.b RETURNING a; END",
                     "CREATE FUNCTION cte(x int) RETURNS bigint LANGUAGE sql BEGIN ATOMIC"
                     "  WITH n AS (INSERT INTO l VALUES (x) RETURNING a) SELECT count(*) FROM n; END",
                     "CREATE FUNCTION upd(x int) RETURNS void LANGUAGE sql BEGIN ATOMIC"
                     "  UPDATE t SET (b, a) = (SELECT 'two', l.a), d[2] = 9, c.f = 7, c.g = 'G' FROM l WHERE t.a = l.a AND l.a = x; END",
                     "CREATE PROCEDURE del(x int) LANGUAGE sql BEGIN ATOMIC DELETE FROM t USING l WHERE t.a = l.a AND l.a = x; END",
                     "CREATE FUNCTION mrg() RETURNS void LANGUAGE sql BEGIN ATOMIC"
                     "  MERGE INTO t USING l ON t.a = l.a WHEN MATCHED THEN UPDATE SET b = 'm' WHEN NOT MATCHED THEN INSERT VALUES (l.a, 'i')"
                     "  WHEN NOT MATCHED BY SOURCE THEN UPDATE SET b = 'alone'; END",
                     "CREATE FUNCTION con() RETURNS void LANGUAGE sql BEGIN ATOMIC"
                     "  INSERT INTO t VALUES (9, 'c') ON CONFLICT ON CONSTRAINT t_u DO NOTHING; END",
                     // A WITH query named twice is bound twice: its `*` is one all the same.
                     "CREATE FUNCTION two(x int) RETURNS bigint LANGUAGE sql BEGIN ATOMIC"
                     "  WITH n AS (INSERT INTO l VALUES (x) RETURNING *), m AS (SELECT * FROM n) SELECT count(*) FROM n, n n2, m, m m2; END",
                     "CREATE VIEW twice AS WITH m AS (SELECT * FROM l) SELECT m.a FROM m, m m2",
                     "CREATE VIEW tv AS SELECT a AS x, b AS y FROM t WHERE a > 0 WITH CHECK OPTION",
                     "CREATE FUNCTION vw(x int) RETURNS text LANGUAGE sql BEGIN ATOMIC"
                     "  INSERT INTO tv VALUES (x, 'v'); UPDATE tv SET y = y || 'w' WHERE tv.x = vw.x; DELETE FROM tv WHERE tv.x = vw.x RETURNING y; END",
                 }) {
                INFO(s);
                CHECK(run(*db, s) == "ok");
            }
            use(*db, "t", "b");
            for (const char* s: {"ALTER TABLE t RENAME TO t2", "ALTER TABLE t2 RENAME b TO b2", "ALTER TABLE t2 RENAME CONSTRAINT t_u TO t_u2"}) {
                INFO(s);
                CHECK(run(*db, s) == "ok");
            }
            use(*db, "t2", "b2");
            REQUIRE(db->close());
        }
        {
            auto db = opened();
            use(*db, "t2", "b2");
            CHECK(run(*db, "SELECT con(); SELECT con()") == "ok");
            const auto body = column_of(*db, "SELECT pg_get_function_sqlbody('con'::regproc)");
            REQUIRE(body.size() == 1);
            CHECK(body[0].contains("ON CONFLICT ON CONSTRAINT t_u2 DO NOTHING"));
            CHECK(run(*db, "ALTER TABLE t2 DROP CONSTRAINT t_u2") == "2BP01");   // con's
            CHECK(run(*db, "DROP VIEW tv") == "2BP01");                          // vw's
            CHECK(run(*db, "DROP TABLE l") == "2BP01");
            CHECK(run(*db, "DROP TABLE t2") == "2BP01");
            CHECK(run(*db, "ALTER TABLE t2 DROP COLUMN b2") == "2BP01");
            CHECK(run(*db, "ALTER TABLE t2 DROP COLUMN d") == "2BP01");   // upd's SET names it
            CHECK(run(*db, "DROP TABLE l CASCADE") == "ok");
            CHECK(column_of(*db, "SELECT proname FROM pg_proc WHERE proname IN ('ins', 'cte', 'upd', 'del', 'mrg', 'con') ORDER BY 1") == Rows{"con", "ins"});
            CHECK(run(*db, "ALTER TABLE t2 DROP CONSTRAINT t_u2 CASCADE") == "ok");
            CHECK(run(*db, "SELECT con()") == "42883");
            CHECK(run(*db, "DROP TABLE t2 CASCADE") == "ok");
            CHECK(column_of(*db, "SELECT proname FROM pg_proc WHERE proname IN ('ins', 'vw')").empty());
            REQUIRE(db->close());
        }
        std::filesystem::remove(path, ec);
    }
}

// S10 (docs/sql-stored-expressions-design.md): a field is named by its type: an attribute renamed (ALTER TYPE), a
// table's column (its row type's field) renamed, and what is stored and names the field goes on, the functions that
// take or give the type too. `(x).*` of a stored query stays the fields it was.
TEST_CASE("sql l3: S10, stored names of a type's fields follow the type", "[sql][l3]")
{
    using Rows = std::vector<std::string>;
    struct Flag {
        Flag() { Binder::check_resolutions = true; }
        ~Flag() { Binder::check_resolutions = false; }
    } flag;
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-l3-fields-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        auto opened = [&] {
            auto db = Database::open(path.string(), kind);
            if (!db) FAIL(memoria::to_string(db.error()));
            return db;
        };
        // `f`, `a`: the attribute's and the column's names now. `errors`: what is refused too
        // (not in a transaction, which an error ends).
        auto use = [&](Database& db, const std::string& f, const std::string& a, bool errors = true) {
            INFO(f << ", " << a);
            CHECK(run(db, "DELETE FROM w") == "ok");
            CHECK(run(db, "DELETE FROM p") == "ok");
            CHECK(run(db, "INSERT INTO w VALUES (1, ROW(5, 'x'), ROW(6, 'y'), ARRAY[ROW(7, 'z')::ct])") == "ok");
            CHECK(column_of(db, "SELECT concat_ws(',', d, gc) FROM w") == Rows{"9,10"});
            if (errors) {
                CHECK(run(db, "INSERT INTO w VALUES (2, ROW(-5, 'x'), ROW(6, 'y'))") == "23514");
                CHECK(run(db, "INSERT INTO w VALUES (3, ROW(5, 'x'), ROW(6, 'y'))") == "23505");
                CHECK(run(db, "INSERT INTO p VALUES (ROW(30, 'p'))") == "23514");
            }
            CHECK(run(db, "INSERT INTO p VALUES (ROW(3, 'p')); INSERT INTO p VALUES (ROW(4, 'p'))") == "ok");
            CHECK(column_of(db, "SELECT concat_ws(',', x, y, z, n) FROM v") == Rows{"5,6,7,3"});
            CHECK(column_of(db, "SELECT concat_ws(',', f, g) FROM star") == Rows{"5,x"});
            CHECK(column_of(db, "SELECT concat_ws(',', f, g) FROM fr") == Rows{"8,m"});
            CHECK(run(db, "REFRESH MATERIALIZED VIEW mv") == "ok");
            CHECK(column_of(db, "SELECT x::text FROM mv") == Rows{"5"});
            CHECK(column_of(db, "SELECT concat_ws(',', ad(), take(ROW(4, 'q')::ct), whole(w), own) FROM w, rowf") == Rows{"3,8,1,1"});
            CHECK(column_of(db, "SELECT concat_ws(',', x, y) FROM whole_row") == Rows{"1,1"});
            CHECK(run(db, "SELECT put(20)") == "ok");
            CHECK(column_of(db, std::format("SELECT concat_ws(',', (c).{0}, (o).f, (made(2)).{0}, (first()).{1}) FROM w", f, a)) == Rows{"21,8,2,1"});
        };
        {
            auto db = opened();
            for (const char* s: {
                     "CREATE TYPE ct AS (f int, g text)",
                     "CREATE TYPE other AS (f int, g text)",
                     "CREATE FUNCTION tf() RETURNS trigger LANGUAGE plpgsql AS 'BEGIN RETURN NEW; END'",
                     "CREATE FUNCTION made(x int) RETURNS ct IMMUTABLE LANGUAGE sql AS $$SELECT ROW(x, 'm')::ct$$",
                     "CREATE FUNCTION mades(x int) RETURNS SETOF ct IMMUTABLE LANGUAGE sql AS $$SELECT ROW(x, 'm')::ct$$",
                     "CREATE TABLE w (a int PRIMARY KEY, c ct CHECK ((c).f > 0), o other CHECK ((o).f > 0), arr ct[], d int DEFAULT (ROW(9, 'd')::ct).f,"
                     "  gc int GENERATED ALWAYS AS ((c).f * 2) STORED)",
                     "CREATE UNIQUE INDEX w_i ON w (((c).f)) WHERE (c).f > 1",
                     "CREATE TRIGGER w_t BEFORE INSERT ON w FOR EACH ROW WHEN ((NEW.c).f > 0) EXECUTE FUNCTION tf()",
                     "CREATE POLICY w_p ON w USING ((c).f > 0)",
                     "CREATE TABLE p (c ct) PARTITION BY RANGE (((c).f))",
                     "CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (0) TO (10)",
                     "CREATE VIEW v AS SELECT (c).f AS x, (o).f AS y, (arr[1]).f AS z, (SELECT (made(3)).f) AS n FROM w WHERE (c).f > 0 ORDER BY (c).f",
                     "CREATE VIEW star AS SELECT (c).* FROM w",
                     "CREATE VIEW fr AS SELECT * FROM mades(8)",
                     "CREATE MATERIALIZED VIEW mv AS SELECT (c).f AS x FROM w",
                     "CREATE FUNCTION ad(x int DEFAULT (ROW(3, 'd')::ct).f) RETURNS int LANGUAGE sql AS 'SELECT $1'",
                     "CREATE FUNCTION take(x ct) RETURNS int LANGUAGE sql RETURN x.f + (x).f",
                     "CREATE FUNCTION whole(x w) RETURNS int LANGUAGE sql RETURN x.a",
                     "CREATE FUNCTION first() RETURNS w LANGUAGE sql AS 'SELECT * FROM w LIMIT 1'",
                     "CREATE VIEW rowf AS SELECT (first()).a AS own",
                     "CREATE VIEW whole_row AS WITH q AS (SELECT a FROM w) SELECT (w).a AS x, (q).a AS y FROM w, q",
                     "CREATE FUNCTION put(x int) RETURNS void LANGUAGE sql BEGIN ATOMIC"
                     "  UPDATE w SET c.f = x + 1, o.f = 8 WHERE (c).f IS NOT NULL; END",
                 }) {
                INFO(s);
                CHECK(run(*db, s) == "ok");
            }
            use(*db, "f", "a");
            CHECK(run(*db, "ALTER TYPE ct RENAME ATTRIBUTE f TO ff") == "ok");
            use(*db, "ff", "a");
            CHECK(run(*db, "ALTER TABLE w RENAME a TO aa") == "ok");
            use(*db, "ff", "aa");
            // Undone with its transaction, the functions' signatures too.
            CHECK(run(*db, "BEGIN; ALTER TYPE ct RENAME ATTRIBUTE ff TO fff; ALTER TABLE w RENAME aa TO aaa") == "ok");
            use(*db, "fff", "aaa", false);
            CHECK(run(*db, "ROLLBACK") == "ok");
            use(*db, "ff", "aa");
            REQUIRE(db->close());
        }
        auto db = opened();
        use(*db, "ff", "aa");
        CHECK(column_of(*db, "SELECT pg_get_expr(polqual, polrelid) FROM pg_policy") == Rows{"((c).ff > 0)"});
        CHECK(column_of(*db, "SELECT pg_get_function_sqlbody('take'::regproc)") == Rows{"RETURN ((x).ff + (x).ff)"});
        // An attribute more: the queries' columns are what they were, the functions take the type as it is.
        CHECK(run(*db, "ALTER TYPE ct ADD ATTRIBUTE h int") == "ok");
        CHECK(column_of(*db, "SELECT concat_ws(',', f, g) FROM star") == Rows{"21,x"});
        CHECK(column_of(*db, "SELECT count(*) FROM pg_attribute WHERE attrelid = 'star'::regclass") == Rows{"2"});
        CHECK(column_of(*db, "SELECT take(c)::text FROM w") == Rows{"42"});
        REQUIRE(db->close());
        std::filesystem::remove(path, ec);
    }
}

// S11 (docs/sql-stored-expressions-design.md): an attribute dropped: refused while what is stored names it, with CASCADE
// that goes too. The columns of a function in FROM are its type's fields, not places: what reads one reads it whatever
// fields come and go before it.
TEST_CASE("sql l3: S11, DROP ATTRIBUTE sees what names the field", "[sql][l3]")
{
    using Rows = std::vector<std::string>;
    struct Flag {
        Flag() { Binder::check_resolutions = true; }
        ~Flag() { Binder::check_resolutions = false; }
    } flag;
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-l3-drop-field-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        auto opened = [&] {
            auto db = Database::open(path.string(), kind);
            if (!db) FAIL(memoria::to_string(db.error()));
            return db;
        };
        // What does not name the field that goes: the same before and after.
        auto rest = [&](Database& db) {
            CHECK(column_of(db, "SELECT concat_ws(',', (SELECT h FROM fh), (SELECT h FROM fo), (SELECT g FROM jp), (SELECT c FROM rc))") == Rows{"7,7,q,3"});
            CHECK(column_of(db, "SELECT concat_ws(',', h, (c).g, keep(c)) FROM w, vh") == Rows{"12,x,x"});
        };
        {
            auto db = opened();
            for (const char* s: {
                     "CREATE TYPE ct AS (f int, g text, h int)",
                     "CREATE FUNCTION tf() RETURNS trigger LANGUAGE plpgsql AS 'BEGIN RETURN NEW; END'",
                     "CREATE FUNCTION made(x int) RETURNS ct IMMUTABLE LANGUAGE plpgsql AS 'DECLARE r ct; BEGIN r.h := x; RETURN r; END'",
                     "CREATE TABLE w (a int PRIMARY KEY, c ct, chk ct CHECK ((chk).f > 0), gc int GENERATED ALWAYS AS ((c).f * 2) STORED)",
                     "INSERT INTO w VALUES (1, ROW(11, 'x', 12), NULL)",
                     "CREATE INDEX w_i ON w (((c).f))",
                     "CREATE TRIGGER w_t BEFORE INSERT ON w FOR EACH ROW WHEN ((NEW.c).f > 0) EXECUTE FUNCTION tf()",
                     "CREATE POLICY w_p ON w USING ((c).f > 0)",
                     "CREATE VIEW vf AS SELECT (c).f FROM w",
                     "CREATE VIEW vs AS SELECT (c).* FROM w",
                     "CREATE VIEW vh AS SELECT (c).h FROM w",
                     "CREATE VIEW vvf AS SELECT f + 1 AS x FROM vf",
                     "CREATE FUNCTION takes(x ct) RETURNS int LANGUAGE sql RETURN (x).f",
                     "CREATE FUNCTION keep(x ct) RETURNS text LANGUAGE sql RETURN (x).g",
                     "CREATE FUNCTION puts(x int) RETURNS void LANGUAGE sql BEGIN ATOMIC UPDATE w SET c.f = x; END",
                     "CREATE FUNCTION ins(x int) RETURNS void LANGUAGE sql BEGIN ATOMIC INSERT INTO w (a, c.f) VALUES (x, 1); END",
                     "CREATE VIEW ff AS SELECT f FROM made(7)",
                     "CREATE VIEW fh AS SELECT h FROM made(7)",
                     "CREATE VIEW fo AS SELECT h, ordinality FROM made(7) WITH ORDINALITY",
                     "CREATE VIEW jp AS SELECT g FROM jsonb_populate_record(NULL::ct, '{\"g\": \"q\"}')",
                     "CREATE TABLE r (a int, b int, c int)",
                     "INSERT INTO r VALUES (1, 2, 3)",
                     "CREATE FUNCTION row1() RETURNS r STABLE LANGUAGE sql AS 'SELECT * FROM r LIMIT 1'",
                     "CREATE VIEW rc AS SELECT c FROM row1()",
                     "CREATE VIEW rj AS SELECT x.c FROM r JOIN row1() x USING (c)",
                 }) {
                INFO(s);
                CHECK(run(*db, s) == "ok");
            }
            rest(*db);
            CHECK(run(*db, "ALTER TYPE ct DROP ATTRIBUTE f") == "2BP01");
            CHECK(run(*db, "ALTER TYPE ct DROP ATTRIBUTE IF EXISTS f RESTRICT") == "2BP01");
            CHECK(run(*db, "ALTER TYPE ct DROP ATTRIBUTE IF EXISTS nosuch") == "ok");
            CHECK(column_of(*db, "SELECT x::text FROM vvf") == Rows{"12"});
            // Renamed, it is the same field.
            CHECK(run(*db, "ALTER TYPE ct RENAME ATTRIBUTE f TO ff") == "ok");
            CHECK(run(*db, "BEGIN; ALTER TYPE ct DROP ATTRIBUTE ff CASCADE; ROLLBACK") == "ok");
            CHECK(column_of(*db, "SELECT x::text FROM vvf") == Rows{"12"});
            REQUIRE(db->close());
        }
        {
            auto db = opened();
            CHECK(run(*db, "ALTER TYPE ct DROP ATTRIBUTE ff") == "2BP01");
            CHECK(run(*db, "ALTER TYPE ct DROP ATTRIBUTE ff CASCADE, ADD ATTRIBUTE z int, ADD ATTRIBUTE f int") == "ok");
            rest(*db);
            // A table's column is its row type's field.
            CHECK(run(*db, "ALTER TABLE r DROP COLUMN a") == "ok");
            rest(*db);
            CHECK(column_of(*db, "SELECT c::text FROM rj") == Rows{"3"});
            CHECK(run(*db, "ALTER TABLE r RENAME c TO cc") == "ok");
            CHECK(column_of(*db, "SELECT c::text FROM rj") == Rows{"3"});   // S19: JOIN USING, a function's column too
            CHECK(run(*db, "ALTER TABLE r ADD COLUMN a int DEFAULT 8, ADD COLUMN c int DEFAULT 9") == "ok");
            CHECK(column_of(*db, "SELECT c::text FROM rj") == Rows{"3"});
            CHECK(run(*db, "DROP VIEW rj") == "ok");
            rest(*db);
            CHECK(run(*db, "ALTER TABLE r DROP COLUMN cc") == "2BP01");
            REQUIRE(db->close());
        }
        auto db = opened();
        rest(*db);
        CHECK(column_of(*db, "SELECT relname FROM pg_class WHERE relkind = 'v' AND relnamespace = 'public'::regnamespace ORDER BY 1")
              == Rows{"fh", "fo", "jp", "rc", "vh"});
        CHECK(column_of(*db, "SELECT proname FROM pg_proc WHERE pronamespace = 'public'::regnamespace ORDER BY 1") == Rows{"keep", "made", "row1", "tf"});
        CHECK(column_of(*db, "SELECT attname FROM pg_attribute WHERE attrelid = 'w'::regclass AND attnum > 0 AND NOT attisdropped ORDER BY attnum")
              == Rows{"a", "c", "chk"});
        CHECK(column_of(*db, "SELECT count(*) FROM pg_constraint WHERE conrelid = 'w'::regclass AND contype = 'c'") == Rows{"0"});
        CHECK(column_of(*db, "SELECT (SELECT count(*) FROM pg_trigger) + (SELECT count(*) FROM pg_policy)") == Rows{"0"});
        CHECK(run(*db, "INSERT INTO w VALUES (2, ROW('y', 5, 6, 7), NULL)") == "ok");
        CHECK(run(*db, "ALTER TABLE r DROP COLUMN cc CASCADE") == "ok");
        CHECK(run(*db, "SELECT * FROM rc") == "42P01");
        CHECK(run(*db, "ALTER TYPE ct DROP ATTRIBUTE z") == "ok");
        REQUIRE(db->close());
        std::filesystem::remove(path, ec);
    }
}

// S12 (docs/sql-stored-expressions-design.md): a column dropped: what reads it is found wherever it is stored, another
// table's policy too, whose every read failed when it was left.
TEST_CASE("sql l3: S12, DROP COLUMN sees what reads the column", "[sql][l3]")
{
    using Rows = std::vector<std::string>;
    struct Flag {
        Flag() { Binder::check_resolutions = true; }
        ~Flag() { Binder::check_resolutions = false; }
    } flag;
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-l3-drop-column-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        auto opened = [&] {
            auto db = Database::open(path.string(), kind);
            if (!db) FAIL(memoria::to_string(db.error()));
            return db;
        };
        auto count = [&](Database& db, const char* of) { return column_of(db, std::format("SELECT count(*) FROM {}", of)); };
        {
            auto db = opened();
            for (const char* s: {
                     "CREATE ROLE reader",
                     "CREATE TABLE w (a int, b int, c int)",
                     "INSERT INTO w VALUES (1, 1, 1)",
                     "CREATE FUNCTION tr() RETURNS w STABLE LANGUAGE sql AS 'SELECT * FROM w LIMIT 1'",
                     "CREATE FUNCTION tf() RETURNS trigger LANGUAGE plpgsql AS 'BEGIN RETURN NEW; END'",
                     "CREATE TABLE e (x int)",
                     "INSERT INTO e VALUES (1), (2)",
                     "GRANT SELECT ON w, e TO reader",
                     "ALTER TABLE e ENABLE ROW LEVEL SECURITY",
                     "CREATE POLICY pc ON e USING (x = (SELECT max(c) FROM w))",
                     "CREATE POLICY pb ON e USING (x = (SELECT max(b) FROM w))",
                     "CREATE TABLE k (x int CHECK (x > (tr()).c), y int DEFAULT (tr()).c, z int DEFAULT (tr()).b)",
                     "CREATE TRIGGER t3 BEFORE INSERT ON e FOR EACH ROW WHEN (NEW.x > (tr()).c) EXECUTE FUNCTION tf()",
                     "CREATE VIEW v1 AS SELECT c FROM w",
                     "CREATE VIEW v2 AS SELECT b FROM w",
                     "CREATE TABLE pt (a int, b int) PARTITION BY RANGE (b)",
                     "CREATE TABLE pt1 PARTITION OF pt FOR VALUES FROM (0) TO (10)",
                     "CREATE VIEW ptv AS SELECT a FROM pt1",
                 }) {
                INFO(s);
                CHECK(run(*db, s) == "ok");
            }
            CHECK(run(*db, "ALTER TABLE w DROP COLUMN c") == "2BP01");
            CHECK(run(*db, "ALTER TABLE pt DROP COLUMN a") == "2BP01");
            // The policy alone is enough.
            CHECK(run(*db, "BEGIN; DROP TABLE k; DROP VIEW v1; DROP TRIGGER t3 ON e") == "ok");
            CHECK(run(*db, "ALTER TABLE w DROP COLUMN c") == "2BP01");
            run(*db, "ROLLBACK");
            CHECK(run(*db, "BEGIN; ALTER TABLE w DROP COLUMN c CASCADE; ROLLBACK") == "ok");
            CHECK(count(*db, "pg_policy") == Rows{"2"});
            CHECK(run(*db, "ALTER TABLE w DROP COLUMN a") == "ok");   // nothing reads it
            REQUIRE(db->close());
        }
        {
            auto db = opened();
            CHECK(run(*db, "ALTER TABLE w DROP COLUMN c") == "2BP01");
            CHECK(run(*db, "ALTER TABLE w DROP COLUMN c CASCADE") == "ok");
            CHECK(run(*db, "ALTER TABLE pt DROP COLUMN a CASCADE") == "ok");
            REQUIRE(db->close());
        }
        auto db = opened();
        CHECK(column_of(*db, "SELECT polname FROM pg_policy") == Rows{"pb"});
        CHECK(column_of(*db, "SELECT relname FROM pg_class WHERE relkind = 'v' AND relnamespace = 'public'::regnamespace") == Rows{"v2"});
        CHECK(count(*db, "pg_trigger") == Rows{"0"});
        CHECK(column_of(*db, "SELECT count(*) FROM pg_constraint WHERE conrelid = 'k'::regclass AND contype = 'c'") == Rows{"0"});
        CHECK(column_of(*db, "SELECT pg_get_expr(adbin, adrelid) FROM pg_attrdef WHERE adrelid = 'k'::regclass") == Rows{"(tr()).b"});
        // What is left works.
        CHECK(run(*db, "INSERT INTO k (x) VALUES (0)") == "ok");
        CHECK(run(*db, "INSERT INTO e VALUES (3)") == "ok");
        CHECK(run(*db, "SET ROLE reader") == "ok");
        CHECK(column_of(*db, "SELECT x::text FROM e") == Rows{"1"});
        CHECK(run(*db, "RESET ROLE") == "ok");
        REQUIRE(db->close());
        std::filesystem::remove(path, ec);
    }
}

// S13 (docs/sql-stored-expressions-design.md): a column of another type: refused under a policy, a trigger, a body, a
// DEFAULT; what is left when it goes through binds.
TEST_CASE("sql l3: S13, ALTER COLUMN TYPE sees what reads the column", "[sql][l3]")
{
    using Rows = std::vector<std::string>;
    struct Flag {
        Flag() { Binder::check_resolutions = true; }
        ~Flag() { Binder::check_resolutions = false; }
    } flag;
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-l3-column-type-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        auto opened = [&] {
            auto db = Database::open(path.string(), kind);
            if (!db) FAIL(memoria::to_string(db.error()));
            return db;
        };
        auto refused = [&](Database& db, const char* sql, const char* message, const char* detail) {
            INFO(sql);
            auto r = db.exec(sql);
            REQUIRE(!r);
            CHECK(sqlstate(r.error()) == "0A000");
            CHECK(sql_message(r.error()) == message);
            CHECK(sql_detail(r.error()) == detail);
        };
        {
            auto db = opened();
            for (const char* s: {
                     "CREATE ROLE reader",
                     "CREATE TABLE w (a int, b int, c int, d int, f int)",
                     "INSERT INTO w VALUES (1, 1, 1, 1, 1)",
                     "CREATE FUNCTION tr() RETURNS w STABLE LANGUAGE sql AS 'SELECT * FROM w LIMIT 1'",
                     "CREATE FUNCTION tf() RETURNS trigger LANGUAGE plpgsql AS 'BEGIN RETURN NEW; END'",
                     "CREATE TABLE e (x int)",
                     "INSERT INTO e VALUES (1), (2)",
                     "GRANT SELECT ON w, e TO reader",
                     "ALTER TABLE e ENABLE ROW LEVEL SECURITY",
                     "CREATE POLICY pa ON e USING (x = (SELECT max(a) FROM w))",
                     "CREATE POLICY own ON w USING (b > 0)",
                     "CREATE TRIGGER t3 BEFORE INSERT ON e FOR EACH ROW WHEN (NEW.x > (tr()).c) EXECUTE FUNCTION tf()",
                     "CREATE FUNCTION fd(x int DEFAULT (tr()).d) RETURNS int LANGUAGE sql AS 'SELECT $1'",
                     "CREATE TABLE k (x int CHECK (x > (tr()).f))",
                     "CREATE MATERIALIZED VIEW mv AS SELECT count(*) AS n FROM w WHERE f > 0",
                     "CREATE TABLE pt (a int, b int) PARTITION BY RANGE (b)",
                     "CREATE TABLE pt1 PARTITION OF pt FOR VALUES FROM (0) TO (10)",
                     "CREATE POLICY pp ON e AS RESTRICTIVE USING (0 = (SELECT count(a) FROM pt1))",
                     "CREATE TYPE ct AS (g int, h int)",
                     "CREATE FUNCTION made(x int) RETURNS ct IMMUTABLE LANGUAGE plpgsql AS 'DECLARE r ct; BEGIN r.g := x; RETURN r; END'",
                     "CREATE POLICY pg ON e USING (x = (made(7)).g)",
                 }) {
                INFO(s);
                CHECK(run(*db, s) == "ok");
            }
            REQUIRE(db->close());
        }
        {
            auto db = opened();
            const char* policy = "cannot alter type of a column used in a policy definition";
            refused(*db, "ALTER TABLE w ALTER COLUMN a TYPE text", policy, "policy pa on table e depends on column \"a\".");
            refused(*db, "ALTER TABLE w ALTER COLUMN b TYPE bigint", policy, "policy own on table w depends on column \"b\".");
            refused(*db, "ALTER TABLE pt ALTER COLUMN a TYPE bigint", policy, "policy pp on table e depends on column \"a\".");
            refused(*db, "ALTER TYPE ct ALTER ATTRIBUTE g TYPE text", policy, "policy pg on table e depends on column \"g\".");
            refused(*db, "ALTER TABLE w ALTER COLUMN c TYPE bigint", "cannot alter type of a column used in a trigger definition",
                    "trigger t3 on table e depends on column \"c\".");
            refused(*db, "ALTER TABLE w ALTER COLUMN d TYPE bigint", "cannot alter type of a column used by a function or procedure",
                    "function fd(integer) depends on column \"d\".");
            // A CHECK and a view of the same columns follow, when they can.
            CHECK(run(*db, "ALTER TABLE w ALTER COLUMN f TYPE text") != "ok");
            CHECK(run(*db, "BEGIN; DROP MATERIALIZED VIEW mv") == "ok");
            CHECK(run(*db, "ALTER TABLE w ALTER COLUMN f TYPE text") == "42883");   // k's CHECK
            run(*db, "ROLLBACK");
            CHECK(run(*db, "ALTER TABLE w ALTER COLUMN f TYPE bigint") == "ok");
            CHECK(run(*db, "ALTER TYPE ct ALTER ATTRIBUTE h TYPE text") == "ok");
            CHECK(run(*db, "DROP POLICY own ON w; ALTER TABLE w ALTER COLUMN b TYPE text") == "ok");
            REQUIRE(db->close());
        }
        auto db = opened();
        CHECK(run(*db, "INSERT INTO k VALUES (5)") == "ok");
        CHECK(run(*db, "INSERT INTO k VALUES (0)") == "23514");
        CHECK(run(*db, "REFRESH MATERIALIZED VIEW mv") == "ok");
        CHECK(column_of(*db, "SELECT n::text FROM mv") == Rows{"1"});
        CHECK(run(*db, "SET ROLE reader") == "ok");
        CHECK(run(*db, "SELECT * FROM e") == "42501");   // pt1 is not the reader's: the policy is asked, and binds
        CHECK(run(*db, "RESET ROLE; GRANT SELECT ON pt1 TO reader; SET ROLE reader") == "ok");
        CHECK(column_of(*db, "SELECT x::text FROM e") == Rows{"1"});
        CHECK(run(*db, "RESET ROLE") == "ok");
        REQUIRE(db->close());
        std::filesystem::remove(path, ec);
    }
}

// S14 (docs/sql-stored-expressions-design.md): a table's rows written anew: a statement's type changes are one, and what
// reads the changed columns is asked: CHECKs, keys, foreign keys, the valid ones only.
TEST_CASE("sql l3: S14, the rows an ALTER TABLE writes anew are asked", "[sql][l3]")
{
    using Rows = std::vector<std::string>;
    struct Flag {
        Flag() { Binder::check_resolutions = true; }
        ~Flag() { Binder::check_resolutions = false; }
    } flag;
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-l3-rows-asked-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        auto opened = [&] {
            auto db = Database::open(path.string(), kind);
            if (!db) FAIL(memoria::to_string(db.error()));
            return db;
        };
        auto refused = [&](Database& db, const char* sql, const char* state, const char* message) {
            INFO(sql);
            auto r = db.exec(sql);
            REQUIRE(!r);
            CHECK(sqlstate(r.error()) == state);
            CHECK(sql_message(r.error()) == message);
        };
        {
            auto db = opened();
            for (const char* s: {
                     "CREATE TABLE t (a int, b int, UNIQUE (a, b), CHECK (a <> b))",
                     "INSERT INTO t VALUES (1, 2), (3, 4)",
                     "CREATE TABLE w (a int, b int)",
                     "INSERT INTO w VALUES (1, 5)",
                     "CREATE FUNCTION wr() RETURNS w LANGUAGE sql AS 'SELECT * FROM w LIMIT 1'",
                     "CREATE TABLE k (x int CONSTRAINT kc CHECK (x < (wr()).b - (wr()).a))",
                     "INSERT INTO k VALUES (3)",
                     "CREATE TABLE n (x int)",
                     "INSERT INTO n VALUES (100)",
                     "ALTER TABLE n ADD CONSTRAINT nc CHECK (x < (wr()).b) NOT VALID",
                     "CREATE TABLE pa (id int PRIMARY KEY)",
                     "CREATE TABLE ch (pid int REFERENCES pa)",
                     "INSERT INTO pa VALUES (1), (2)",
                     "INSERT INTO ch VALUES (2)",
                     "CREATE TABLE p (k int, v int) PARTITION BY RANGE (k)",
                     "CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (0) TO (10)",
                     "INSERT INTO p VALUES (1, 1), (2, 2)",
                     "ALTER TABLE p1 ADD CONSTRAINT p1u UNIQUE (v), ADD CONSTRAINT p1c CHECK (v < 50)",
                     "CREATE TABLE g (a int, g int GENERATED ALWAYS AS (a * 2) STORED UNIQUE)",
                     "INSERT INTO g VALUES (1), (2)",
                 }) {
                INFO(s);
                CHECK(run(*db, s) == "ok");
            }
            REQUIRE(db->close());
        }
        {
            auto db = opened();
            // One change: the columns exchanged; the key and the CHECK over both see the new rows alone.
            CHECK(run(*db, "ALTER TABLE t ALTER a TYPE bigint USING b, ALTER b TYPE bigint USING a") == "ok");
            CHECK(column_of(*db, "SELECT a::text || ' ' || b FROM t ORDER BY a") == Rows{"2 1", "4 3"});
            CHECK(run(*db, "ALTER TABLE t ALTER a TYPE int USING 0, ALTER b TYPE int USING b") == "ok");
            refused(*db, "ALTER TABLE t ALTER a TYPE int, ALTER a TYPE text", "0A000", "cannot alter type of column \"a\" twice");
            refused(*db, "ALTER TABLE t ALTER a TYPE int USING b", "23514", "check constraint \"t_check\" of relation \"t\" is violated by some row");
            // Another table's rows; those a NOT VALID one let in are not asked.
            refused(*db, "ALTER TABLE w ALTER a TYPE int USING 4", "23514", "check constraint \"kc\" of relation \"k\" is violated by some row");
            CHECK(run(*db, "ALTER TABLE w ALTER a TYPE bigint USING 4, ALTER b TYPE bigint USING 8") == "ok");
            CHECK(run(*db, "ALTER TABLE n ALTER x TYPE bigint, ADD y int DEFAULT 1") == "ok");
            // Foreign keys, from both sides.
            const char* fk = "insert or update on table \"ch\" violates foreign key constraint \"ch_pid_fkey\"";
            refused(*db, "ALTER TABLE pa ALTER id TYPE int USING id + 100", "23503", fk);
            refused(*db, "ALTER TABLE ch ALTER pid TYPE int USING pid + 100", "23503", fk);
            CHECK(run(*db, "ALTER TABLE pa ALTER id TYPE bigint USING 3 - id") == "ok");
            // A partition's own key and CHECK; a CHECK that comes with a column.
            refused(*db, "ALTER TABLE p ALTER v TYPE int USING 5", "23505", "could not create unique index \"p1u\"");
            refused(*db, "ALTER TABLE p ALTER v TYPE int USING v + 48", "23514", "check constraint \"p1c\" of relation \"p1\" is violated by some row");
            refused(*db, "ALTER TABLE p ALTER v TYPE int USING NULL, ALTER v SET NOT NULL", "23502", "column \"v\" of relation \"p1\" contains null values");
            refused(*db, "ALTER TABLE p ADD c int DEFAULT 3 CHECK (c < 2)", "23514", "check constraint \"p_c_check\" of relation \"p1\" is violated by some row");
            // A generated column's key.
            refused(*db, "ALTER TABLE g ALTER g SET EXPRESSION AS (5)", "23505", "could not create unique index \"g_g_key\"");
            refused(*db, "ALTER TABLE g ALTER g TYPE bigint USING 5", "42611", "cannot specify USING when altering type of generated column");
            REQUIRE(db->close());
        }
        auto db = opened();
        CHECK(column_of(*db, "SELECT a::text || ' ' || b FROM t ORDER BY b") == Rows{"0 1", "0 3"});
        CHECK(column_of(*db, "SELECT a::text || ' ' || b FROM w") == Rows{"4 8"});
        CHECK(column_of(*db, "SELECT id::text FROM pa ORDER BY id") == Rows{"1", "2"});
        CHECK(column_of(*db, "SELECT v::text FROM p ORDER BY k") == Rows{"1", "2"});
        CHECK(column_of(*db, "SELECT g::text FROM g ORDER BY a") == Rows{"2", "4"});
        CHECK(run(*db, "INSERT INTO k VALUES (4)") == "23514");
        CHECK(run(*db, "INSERT INTO n VALUES (9, 9)") == "23514");
        CHECK(run(*db, "INSERT INTO ch VALUES (3)") == "23503");
        REQUIRE(db->close());
        std::filesystem::remove(path, ec);
    }
}

// S15 (docs/sql-stored-expressions-design.md): what a body names is looked up when it is made, not at its calls:
// ON CONFLICT's target; a WITH query that nothing reads.
TEST_CASE("sql l3: S15, a body's names are looked up when it is made", "[sql][l3]")
{
    using Rows = std::vector<std::string>;
    struct Flag {
        Flag() { Binder::check_resolutions = true; }
        ~Flag() { Binder::check_resolutions = false; }
    } flag;
    auto db = Database::open();
    REQUIRE(db);
    for (const char* s: {
             "CREATE ROLE reader",
             "CREATE TABLE t (a int PRIMARY KEY, b int, CONSTRAINT bc CHECK (b > 0))",
             "CREATE TABLE secret (x int)",
         }) {
        INFO(s);
        CHECK(run(*db, s) == "ok");
    }
    auto made = [&](const std::string& target) {
        const std::string insert = "INSERT INTO t VALUES (1, 1) ON CONFLICT " + target;
        const auto quoted = run(*db, "CREATE OR REPLACE FUNCTION f() RETURNS void LANGUAGE sql AS '" + insert + "'");
        const auto tree = run(*db, "CREATE OR REPLACE FUNCTION g() RETURNS void LANGUAGE sql BEGIN ATOMIC " + insert + "; END");
        CHECK(quoted == tree);
        return tree;
    };
    CHECK(made("ON CONSTRAINT nosuch DO NOTHING") == "42704");
    CHECK(made("(a, nosuch) DO NOTHING") == "42703");
    CHECK(made("((nosuch + 1)) DO NOTHING") == "42703");
    CHECK(made("(a) WHERE nosuch > 1 DO NOTHING") == "42703");
    CHECK(made("DO UPDATE SET b = 1") == "42601");
    // Whether it has an index is the run's question.
    CHECK(made("ON CONSTRAINT bc DO NOTHING") == "ok");
    CHECK(run(*db, "SELECT g()") == "42809");
    CHECK(made("ON CONSTRAINT t_pkey DO UPDATE SET b = t.b + 1") == "ok");
    CHECK(run(*db, "SELECT g(); SELECT f(); SELECT g()") == "ok");
    CHECK(column_of(*db, "SELECT b::text FROM t") == Rows{"3"});
    // A WITH query that nothing reads: held, and bound for its errors alone.
    CHECK(run(*db, "WITH x AS (SELECT nosuch FROM t) SELECT 1") == "42703");
    CHECK(run(*db, "WITH x (p, q) AS (SELECT a FROM t) SELECT 1") == "42P10");
    CHECK(run(*db, "CREATE VIEW v AS WITH x AS (SELECT * FROM secret), y AS (SELECT * FROM x) SELECT 1 AS one") == "ok");
    CHECK(run(*db, "DROP TABLE secret") == "2BP01");
    CHECK(run(*db, "CREATE FUNCTION h() RETURNS int LANGUAGE sql BEGIN ATOMIC WITH x AS (DELETE FROM t) SELECT 1; END") == "ok");
    CHECK(run(*db, "SET ROLE reader; WITH x AS (SELECT * FROM secret) SELECT 1") == "ok");
    CHECK(run(*db, "SELECT * FROM secret") == "42501");
    CHECK(run(*db, "RESET ROLE; SELECT h()") == "ok");
    CHECK(column_of(*db, "SELECT count(*)::text FROM t") == Rows{"0"});
}

// S16 (docs/sql-stored-expressions-design.md): a constraint and its index are one name: renamed by either, it keeps
// its OID and its comments, and the store that is opened again has them.
TEST_CASE("sql l3: S16, a constraint renamed by its index or by itself", "[sql][l3]")
{
    using Rows = std::vector<std::string>;
    struct Flag {
        Flag() { Binder::check_resolutions = true; }
        ~Flag() { Binder::check_resolutions = false; }
    } flag;
    const char* Constraints = "SELECT c.conname || ' ' || c.oid || ' ' || c.conindid || ' ' || coalesce(obj_description(c.oid, 'pg_constraint'), '-')"
                              " || ' ' || coalesce(obj_description(c.conindid, 'pg_class'), '-') FROM pg_constraint c"
                              " WHERE c.conrelid IN (SELECT oid FROM pg_class WHERE relname IN ('t', 'p', 'p1')) ORDER BY c.oid";
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-l3-ren-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        Rows before, after;
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            for (const char* s: {
                     "CREATE TABLE r (a int PRIMARY KEY)",
                     "CREATE TABLE t (a int CONSTRAINT tk PRIMARY KEY, b int CONSTRAINT tf REFERENCES r, CONSTRAINT tc CHECK (b > 0))",
                     "CREATE UNIQUE INDEX tu ON t (b)",
                     "CREATE TABLE p (a int CONSTRAINT pk PRIMARY KEY) PARTITION BY RANGE (a)",
                     "CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (0) TO (10)",
                     "COMMENT ON CONSTRAINT tk ON t IS 'key'",
                     "COMMENT ON INDEX tk IS 'index'",
                     "COMMENT ON CONSTRAINT tf ON t IS 'fkey'",
                     "COMMENT ON CONSTRAINT tc ON t IS 'check'",
                     "COMMENT ON INDEX p1_pkey IS 'leaf'",
                     "CREATE FUNCTION f() RETURNS void LANGUAGE sql BEGIN ATOMIC INSERT INTO t VALUES (1, 1) ON CONFLICT ON CONSTRAINT tk DO NOTHING; END",
                     "INSERT INTO r VALUES (1)",
                 }) {
                INFO(s);
                CHECK(run(*db, s) == "ok");
            }
            before = column_of(*db, Constraints);
            // An index is no constraint; a name is one relation's and one constraint's of its table.
            CHECK(run(*db, "ALTER TABLE t RENAME CONSTRAINT tu TO x") == "42704");
            CHECK(run(*db, "ALTER INDEX tk RENAME TO tu") == "42P07");
            CHECK(run(*db, "ALTER INDEX tk RENAME TO tc") == "42710");
            CHECK(run(*db, "ALTER VIEW tk RENAME TO x") == "42809");
            for (const char* s: {
                     "ALTER INDEX tk RENAME TO tk2",
                     "ALTER TABLE t RENAME CONSTRAINT tf TO tf2",
                     "ALTER TABLE t RENAME CONSTRAINT tc TO tc2",
                     "ALTER INDEX pk RENAME TO pk2",
                     "ALTER TABLE p1 RENAME CONSTRAINT p1_pkey TO p1k",
                     "ALTER INDEX p1k RENAME TO p1k2",
                 }) {
                INFO(s);
                CHECK(run(*db, s) == "ok");
            }
            after = column_of(*db, Constraints);
            REQUIRE(after.size() == before.size());
            for (size_t i = 0; i < after.size(); i++) {   // all but the name
                CHECK(after[i].substr(after[i].find(' ')) == before[i].substr(before[i].find(' ')));
            }
            REQUIRE(db->close());
        }
        auto db = Database::open(path.string(), kind);
        REQUIRE(db);
        CHECK(column_of(*db, Constraints) == after);
        CHECK(run(*db, "SELECT f(); SELECT f()") == "ok");
        CHECK(run(*db, "INSERT INTO t VALUES (2, 5)") == "23503");
        CHECK(run(*db, "INSERT INTO t VALUES (1, 1)") == "23505");
        CHECK(column_of(*db, "SELECT inhrelid::regclass || ' ' || inhparent::regclass FROM pg_inherits ORDER BY 1") == Rows{"p1 p", "p1k2 pk2"});
        CHECK(run(*db, "ALTER TABLE p DROP CONSTRAINT pk2") == "ok");
        CHECK(run(*db, "INSERT INTO p VALUES (1), (1)") == "ok");
        CHECK(run(*db, "ALTER TABLE t DROP CONSTRAINT tf2") == "ok");
        REQUIRE(db->close());
        std::filesystem::remove(path, ec);
    }
}

// S17 (docs/sql-stored-expressions-design.md): ADD CONSTRAINT .. USING INDEX: the index is the key, with its rows'
// container, its OID and its comment, and the store that is opened again has it so.
TEST_CASE("sql l3: S17, a constraint of an index that is there", "[sql][l3]")
{
    using Rows = std::vector<std::string>;
    struct Flag {
        Flag() { Binder::check_resolutions = true; }
        ~Flag() { Binder::check_resolutions = false; }
    } flag;
    const char* Indexes = "SELECT relname || ' ' || oid || ' ' || coalesce(obj_description(oid, 'pg_class'), '-') FROM pg_class"
                          " WHERE relkind = 'i' AND relnamespace = 'public'::regnamespace ORDER BY oid";
    const char* Constraints = "SELECT conrelid::regclass || ' ' || conname || ' ' || pg_get_constraintdef(oid) FROM pg_constraint"
                              " WHERE contype IN ('p', 'u') ORDER BY 1";
    const Rows keys{"p1 pk1 PRIMARY KEY (v)", "t t_b UNIQUE (b)", "t tk PRIMARY KEY (s, a)", "u u_a PRIMARY KEY (a)"};
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-l3-uix-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        Rows after;
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            for (const char* s: {
                     "CREATE TABLE t (a int, b int, s text, big text)",
                     "INSERT INTO t SELECT g, -g, 's' || g, repeat('x', 5000) FROM generate_series(1, 200) g",
                     "CREATE UNIQUE INDEX t_s ON t (s, a)",
                     "CREATE UNIQUE INDEX t_b ON t (b)",
                     "CREATE INDEX t_plain ON t (a)",
                     "COMMENT ON INDEX t_s IS 'by s'",
                     "CREATE TABLE u (a int, b int)",
                     "INSERT INTO u SELECT g, g FROM generate_series(1, 200) g",
                     "CREATE UNIQUE INDEX u_a ON u (a)",
                     "COMMENT ON INDEX u_a IS 'by a'",
                     "CREATE TABLE p (k int, v int) PARTITION BY RANGE (k)",
                     "CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (0) TO (1000)",
                     "CREATE UNIQUE INDEX p1_v ON p1 (v)",
                     "INSERT INTO p SELECT g, g FROM generate_series(1, 200) g",
                 }) {
                INFO(s);
                CHECK(run(*db, s) == "ok");
            }
            const auto before = column_of(*db, Indexes);
            CHECK(run(*db, "ALTER TABLE t ADD UNIQUE USING INDEX nosuch") == "42704");
            CHECK(run(*db, "ALTER TABLE t ADD UNIQUE USING INDEX u_a") == "55000");
            CHECK(run(*db, "ALTER TABLE t ADD UNIQUE USING INDEX t_plain") == "42809");
            CHECK(run(*db, "CREATE TABLE x (a int, UNIQUE USING INDEX t_b)") == "0A000");
            CHECK(run(*db, "ALTER TABLE t ADD CONSTRAINT tk PRIMARY KEY USING INDEX t_s, ADD UNIQUE USING INDEX t_b") == "ok");
            CHECK(run(*db, "ALTER TABLE t ADD UNIQUE USING INDEX t_b") == "55000");
            CHECK(run(*db, "ALTER TABLE u ADD PRIMARY KEY USING INDEX u_a") == "ok");
            CHECK(run(*db, "ALTER TABLE p1 ADD CONSTRAINT pk1 PRIMARY KEY USING INDEX p1_v") == "ok");
            after = column_of(*db, Indexes);
            REQUIRE(after.size() == before.size());
            for (size_t i = 0; i < after.size(); i++) {   // all but the name
                CHECK(after[i].substr(after[i].find(' ')) == before[i].substr(before[i].find(' ')));
            }
            CHECK(column_of(*db, Constraints) == keys);
            REQUIRE(db->close());
        }
        for (int again = 0; again < 2; again++) {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            CHECK(column_of(*db, Indexes) == after);
            CHECK(column_of(*db, Constraints) == keys);
            CHECK(run(*db, "INSERT INTO t VALUES (7, 1000, 's7', '')") == "23505");
            CHECK(run(*db, "INSERT INTO t VALUES (1000, -7, 's', '')") == "23505");
            CHECK(run(*db, "INSERT INTO t VALUES (1000, 1000, NULL, '')") == "23502");
            CHECK(run(*db, "INSERT INTO u VALUES (7, 7)") == "23505");
            CHECK(run(*db, "INSERT INTO p VALUES (300, 7)") == "23505");
            CHECK(column_of(*db, "SELECT a::text FROM t WHERE b = -7") == Rows{"7"});
            CHECK(column_of(*db, "SELECT length(big)::text FROM t WHERE s = 's7' AND a = 7") == Rows{"5000"});
            CHECK(column_of(*db, "SELECT b::text FROM u WHERE a = 7") == Rows{"7"});
            CHECK(column_of(*db, "SELECT k::text FROM p WHERE v = 7") == Rows{"7"});
            REQUIRE(db->close());
        }
        auto db = Database::open(path.string(), kind);
        REQUIRE(db);
        CHECK(run(*db, "ALTER TABLE t DROP CONSTRAINT tk, DROP CONSTRAINT t_b") == "ok");
        CHECK(run(*db, "ALTER TABLE u DROP CONSTRAINT u_a") == "ok");
        CHECK(run(*db, "ALTER TABLE p1 DROP CONSTRAINT pk1") == "ok");
        CHECK(run(*db, "INSERT INTO t VALUES (7, -7, 's7', ''); INSERT INTO u VALUES (7, 7); INSERT INTO p VALUES (300, 7)") == "ok");
        CHECK(column_of(*db, "SELECT count(*)::text FROM t") == Rows{"201"});
        REQUIRE(db->close());
        std::filesystem::remove(path, ec);
    }
}

// S18 (docs/sql-stored-expressions-design.md): ALTER VIEW .. RENAME COLUMN: the readers' trees, their texts, the store
// opened again.
TEST_CASE("sql l3: S18, a view's column renamed", "[sql][l3]")
{
    using Rows = std::vector<std::string>;
    struct Flag {
        Flag() { Binder::check_resolutions = true; }
        ~Flag() { Binder::check_resolutions = false; }
    } flag;
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-l3-vcol-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        const auto holds = [](Database& db, const char* a) {
            CHECK(column_of(db, std::format("SELECT {}::text FROM v", a)) == Rows{"3"});
            CHECK(column_of(db, "SELECT s::text FROM w") == Rows{"3"});
            CHECK(column_of(db, "SELECT s::text FROM ws") == Rows{"3"});
            CHECK(column_of(db, "SELECT s::text FROM wx") == Rows{"3"});
            CHECK(column_of(db, "SELECT n::text FROM iv") == Rows{"3"});
            CHECK(column_of(db, "SELECT f()::text") == Rows{"3"});
            CHECK(column_of(db, "SELECT pg_get_viewdef('w'::regclass)")
                  == Rows{std::format(" SELECT a,\n    {}\n   FROM v\n  WHERE (b > 0);", std::string(a) == "s" ? "s" : std::string(a) + " AS s")});
        };
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            for (const char* s: {
                     "CREATE TABLE t (a int NOT NULL, b int NOT NULL)",
                     "INSERT INTO t VALUES (1, 2)",
                     "CREATE VIEW v AS SELECT a, b, a + b AS s FROM t",
                     "CREATE VIEW w AS SELECT a, s FROM v WHERE b > 0",
                     "CREATE VIEW ws AS SELECT * FROM v",
                     "CREATE VIEW wx AS SELECT x.s FROM (SELECT p, s FROM v AS y (p)) x",
                     "CREATE MATERIALIZED VIEW iv WITH (incremental = true) AS SELECT s AS n FROM v",
                     "CREATE FUNCTION f() RETURNS int LANGUAGE sql BEGIN ATOMIC SELECT s FROM v; END",
                 }) {
                INFO(s);
                CHECK(run(*db, s) == "ok");
            }
            holds(*db, "s");
            CHECK(run(*db, "ALTER VIEW v RENAME COLUMN nosuch TO x") == "42703");
            CHECK(run(*db, "ALTER VIEW v RENAME COLUMN s TO a") == "42701");
            CHECK(run(*db, "ALTER VIEW t RENAME COLUMN a TO x") == "42809");
            CHECK(run(*db, "ALTER VIEW v RENAME COLUMN s TO total") == "ok");
            holds(*db, "total");
            CHECK(run(*db, "UPDATE t SET b = 2 WHERE a = 1") == "ok");
            holds(*db, "total");
            // Under a join's USING (S19).
            CHECK(run(*db, "CREATE VIEW j AS SELECT v.b FROM v JOIN t USING (a)") == "ok");
            CHECK(run(*db, "ALTER VIEW v RENAME COLUMN a TO x") == "ok");
            CHECK(column_of(*db, "SELECT b::text FROM j") == Rows{"2"});
            CHECK(run(*db, "ALTER VIEW v RENAME COLUMN x TO a") == "ok");
            CHECK(run(*db, "DROP VIEW j") == "ok");
            REQUIRE(db->close());
        }
        for (int again = 0; again < 2; again++) {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            holds(*db, again ? "s" : "total");
            // The columns' names kept by a replacement, whatever its list of them.
            if (!again) {
                CHECK(run(*db, "CREATE OR REPLACE VIEW v AS SELECT a, b, a + b AS s FROM t") == "42P16");
                CHECK(run(*db, "CREATE OR REPLACE VIEW v AS SELECT a, b, b + a AS total FROM t") == "ok");
                holds(*db, "total");
                // A program's text (Q2b's law wants the text that its tree has, the old names').
                Binder::check_resolutions = false;
                CHECK(run(*db, "CREATE VIEW dv AS DATALOG $$.table v(total or 0) .decl r(n: number) .output r r(S) :- v(S).$$") == "ok");
                CHECK(run(*db, "ALTER TABLE v RENAME total TO s") == "ok");
                CHECK(column_of(*db, "SELECT n::text FROM dv") == Rows{"3"});
                CHECK(column_of(*db, "SELECT pg_get_viewdef('dv'::regclass)")
                      == Rows{"DATALOG $$.table v(s as total or 0) .decl r(n: number) .output r r(S) :- v(S).$$;"});
                CHECK(run(*db, "DROP VIEW dv") == "ok");
                Binder::check_resolutions = true;
                holds(*db, "s");
            }
            REQUIRE(db->close());
        }
        std::filesystem::remove(path, ec);
    }
}

// S19 (docs/sql-stored-expressions-design.md): the columns of USING and NATURAL. The laws: whatever columns the
// relations get, lose and rename, a stored query's rows are what they were, and its printed text makes the same query;
// NATURAL's tree is that of its USING.
TEST_CASE("sql l3: S19, the columns of stored joins", "[sql][l3]")
{
    using Rows = std::vector<std::string>;
    struct Flag {
        Flag() { Binder::check_resolutions = true; }
        ~Flag() { Binder::check_resolutions = false; }
    } flag;
    const std::vector<std::pair<std::string, std::string>> views = {
        {"n", "SELECT * FROM p NATURAL JOIN q"},
        {"nl", "SELECT p.x, q.v FROM p NATURAL LEFT JOIN q"},
        {"nr", "SELECT * FROM p NATURAL RIGHT JOIN q"},
        {"nf", "SELECT k, p.x, q.v FROM p NATURAL FULL JOIN q"},
        {"none", "SELECT o.g, q.v FROM (SELECT 5 AS g) o NATURAL JOIN q"},
        {"nonel", "SELECT o.g, q.v FROM (SELECT 5 AS g) o NATURAL LEFT JOIN q"},
        {"u3", "SELECT * FROM (p JOIN q USING (k)) JOIN r USING (k)"},
        {"on3", "SELECT p.x, r.w FROM (p JOIN q ON p.k = q.k) JOIN r USING (w)"},
        {"al", "SELECT a.y, b.v FROM p a (k, y) JOIN q b USING (k)"},
        {"self", "SELECT a.x FROM p a JOIN p b USING (k, x)"},
        {"twice", "SELECT q.v, (SELECT max(q.x) FROM p q) AS s FROM p JOIN q USING (k)"},
        {"full3", "SELECT k, p.x, q.v, r.w FROM (p FULL JOIN q USING (k)) FULL JOIN r USING (k)"},
        {"bare", "SELECT k, c.z FROM p FULL JOIN q USING (k), c"},
        {"inner1", "SELECT (SELECT max(c.z + k) FROM c) AS s FROM p FULL JOIN q USING (k)"},
        {"inner2", "SELECT (SELECT (SELECT max(k) FROM c d) + max(c.z) FROM c) AS s FROM p FULL JOIN q USING (k)"},
        {"sub", "SELECT s.k, s.v FROM (SELECT k, v FROM q) s JOIN p USING (k)"},
        {"cte", "WITH c AS (SELECT * FROM q) SELECT c.v, p.x FROM c NATURAL JOIN p"},
        {"over", "SELECT pv.x, q.v FROM pv NATURAL JOIN q"},
        {"row", "SELECT (q).v AS a, q.v IS NULL AS b FROM p LEFT JOIN q USING (k)"},
    };
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-l3-joins-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::optional<Database> db;
        const auto open = [&] {
            db.reset();   // its lock of the file
            auto d = Database::open(path.string(), kind);
            REQUIRE(d);
            db.emplace(std::move(*d));
        };
        open();
        const auto ok = [&](const std::string& sql) {
            INFO(sql);
            CHECK(run(*db, sql) == "ok");
        };
        ok("CREATE TABLE p (k int, x int)");
        ok("CREATE TABLE q (k int, v int)");
        ok("CREATE TABLE r (k int, w int)");
        ok("CREATE TABLE c (z int); INSERT INTO c VALUES (7)");
        ok("INSERT INTO p VALUES (1, 10), (2, 20), (3, 30); INSERT INTO q VALUES (2, 200), (3, 300), (4, 400); INSERT INTO r VALUES (3, 7), (5, 8)");
        ok("CREATE VIEW pv AS SELECT k, x FROM p");
        for (const auto& [name, text]: views) {
            if (name == "on3") continue;
            ok(std::format("CREATE VIEW {} AS {}", name, text));
        }
        CHECK(run(*db, "CREATE VIEW on3 AS " + views[7].second) == "42703");   // no w on the left
        ok("CREATE VIEW on3 AS SELECT p.x, o.z FROM (p JOIN q ON p.k = q.k) JOIN (SELECT 20 AS x, 9 AS z) o USING (x)");
        ok("CREATE MATERIALIZED VIEW m AS SELECT q.v, p.x FROM p NATURAL JOIN q");
        ok("CREATE MATERIALIZED VIEW iv WITH (incremental = true) AS SELECT q.v, p.x FROM p JOIN q USING (k)");
        ok("CREATE FUNCTION f1() RETURNS bigint LANGUAGE sql BEGIN ATOMIC SELECT sum(q.v + p.x) FROM p NATURAL JOIN q; END");
        ok("CREATE FUNCTION f2() RETURNS bigint LANGUAGE sql BEGIN ATOMIC SELECT sum((SELECT max(c.z + k) FROM c)) FROM p FULL JOIN q USING (k); END");
        ok("CREATE FUNCTION f3() RETURNS bigint LANGUAGE sql BEGIN ATOMIC SELECT sum(q.v + (SELECT max(q.x) FROM p q)) FROM p JOIN q USING (k); END");
        ok("CREATE TABLE pol (a int); INSERT INTO pol VALUES (1), (2), (3), (4)");
        ok("CREATE POLICY po ON pol USING (a IN (SELECT q.k FROM p JOIN q USING (k)))");
        ok("ALTER TABLE pol ENABLE ROW LEVEL SECURITY");
        ok("CREATE ROLE reader; GRANT SELECT ON pol, p, q TO reader");

        // NATURAL is its USING.
        for (const auto& [natural, using_]: {std::pair{"p NATURAL JOIN q", "p JOIN q USING (k)"}, std::pair{"p NATURAL FULL JOIN q", "p FULL JOIN q USING (k)"}}) {
            ok(std::format("CREATE VIEW t1 AS SELECT * FROM {}; CREATE VIEW t2 AS SELECT * FROM {}", natural, using_));
            CHECK(column_of(*db, "SELECT pg_get_viewdef('t1'::regclass)") == column_of(*db, "SELECT pg_get_viewdef('t2'::regclass)"));
            ok("DROP VIEW t1, t2");
        }

        const auto rows_of = [&](const std::string& view) { return column_of(*db, std::format("SELECT t::text FROM {} t ORDER BY 1", view)); };
        const auto state = [&] {
            std::map<std::string, Rows> r;
            for (const auto& [name, text]: views) r[name] = rows_of(name);
            ok("REFRESH MATERIALIZED VIEW m");
            r["m"] = rows_of("m");
            r["iv"] = rows_of("iv");
            for (const char* f: {"f1", "f2", "f3"}) r[f] = column_of(*db, std::format("SELECT {}()::text", f));
            ok("SET ROLE reader");
            r["pol"] = rows_of("pol");
            ok("RESET ROLE");
            return r;
        };
        const auto first = state();
        CHECK(first.at("n") == Rows{"(2,20,200)", "(3,30,300)"});
        CHECK(first.at("nf") == Rows{"(1,10,)", "(2,20,200)", "(3,30,300)", "(4,,400)"});
        CHECK(first.at("inner1") == Rows{"(10)", "(11)", "(8)", "(9)"});
        CHECK(first.at("pol") == Rows{"(2)", "(3)"});

        std::map<std::string, Rows> cols = {{"p", {"k", "x"}}, {"q", {"k", "v"}}, {"r", {"k", "w"}}, {"c", {"z"}}, {"pv", {"k", "x"}}};
        const std::map<std::string, size_t> own = {{"p", 2}, {"q", 2}, {"r", 2}, {"c", 1}, {"pv", 2}};
        const Rows names = {"k", "x", "v", "w", "g", "z", "y", "k_1", "s"};
        std::mt19937 rng(20261227);
        const auto any = [&](size_t n) { return size_t(rng() % n); };
        for (int step = 0; step < 60; step++) {
            const std::string rel = Rows{"p", "q", "r", "c", "pv"}[any(5)];
            auto& cs = cols.at(rel);
            Rows free;
            for (const auto& n: names) {
                if (std::ranges::find(cs, n) == cs.end()) free.push_back(n);
            }
            const std::string name = free[any(free.size())];
            std::string sql;
            if (const size_t what = any(4); what == 0 && rel != "pv" && cs.size() < 5) {
                sql = std::format("ALTER TABLE {} ADD COLUMN {} int DEFAULT {}", rel, name, step);
                cs.push_back(name);
            }
            else if (what == 1 && cs.size() > own.at(rel)) {   // one that no query reads
                sql = std::format("ALTER TABLE {} DROP COLUMN {}", rel, cs.back());
                cs.pop_back();
            }
            else {
                const size_t c = any(cs.size());
                sql = std::format("ALTER {} {} RENAME COLUMN {} TO {}", rel == "pv" ? "VIEW" : "TABLE", rel, cs[c], name);
                cs[c] = name;
            }
            INFO("step " << step << ": " << sql);
            ok(sql);
            const auto now = state();
            for (const auto& [what, rows]: first) {
                INFO(what);
                CHECK(now.at(what) == rows);
            }
            if (step % 5 == 0) {
                for (const auto& [name, text]: views) {
                    const auto def = column_of(*db, std::format("SELECT pg_get_viewdef('{}'::regclass)", name))[0];
                    INFO(name << ": " << def);
                    ok("CREATE VIEW copy AS " + def);
                    CHECK(rows_of("copy") == first.at(name));
                    ok("DROP VIEW copy");
                }
            }
            if (step % 20 == 19) {
                REQUIRE(db->close());
                open();
                CHECK(state() == first);
            }
        }
        // What a join reads is not dropped; a side's column named twice is refused, as PostgreSQL's.
        CHECK(run(*db, std::format("ALTER TABLE q DROP COLUMN {}", cols.at("q")[0])) == "2BP01");
        ok("CREATE TABLE e (k int, x int)");
        CHECK(run(*db, "SELECT * FROM (e a CROSS JOIN e b) JOIN e c USING (k)") == "42702");
        CHECK(run(*db, "SELECT * FROM e c NATURAL JOIN (e a CROSS JOIN e b)") == "42702");
        CHECK(run(*db, "SELECT * FROM e a JOIN e b USING (k, k)") == "42701");
        // The whole row of a relation with column aliases is the relation's; (a).* is a.*.
        ok("INSERT INTO e VALUES (1, 2)");
        CHECK(column_of(*db, "SELECT row_to_json(a)::text FROM e AS a (y, z)") == Rows{"{\"k\":1,\"x\":2}"});
        CHECK(column_of(*db, "SELECT row_to_json(o)::text FROM (SELECT (a).* FROM e AS a (y, z)) o") == Rows{"{\"y\":1,\"z\":2}"});
        CHECK(column_of(*db, "SELECT row_to_json(a)::text FROM (SELECT 1 AS k) AS a (y)") == Rows{"{\"y\":1}"});
        // A view that OR REPLACE gives a column of a join's name.
        ok("CREATE VIEW ev AS SELECT k FROM e");
        ok("CREATE VIEW ej AS SELECT o.z FROM (ev CROSS JOIN e) JOIN (SELECT 2 AS x, 9 AS z) o USING (x)");
        ok("CREATE OR REPLACE VIEW ev AS SELECT k, x FROM e");
        CHECK(column_of(*db, "SELECT z::text FROM ej") == Rows{"9"});
        REQUIRE(db->close());
        std::filesystem::remove(path, ec);
    }
}

// S20 (docs/sql-stored-expressions-design.md): what FOR UPDATE and FOR SHARE lock. The laws, over random queries: a
// stored query's text has a clause for each range that is locked, and that text makes the same query; a role needs
// UPDATE of the relations that are locked, whose UPDATE policies apply, and of no others, asked by itself or in a body.
TEST_CASE("sql l3: S20, the ranges that FOR UPDATE locks", "[sql][l3]")
{
    using Names = std::vector<std::string>;
    struct Flag {
        Flag() { Binder::check_resolutions = true; }
        ~Flag() { Binder::check_resolutions = false; }
    } flag;
    struct Item {
        std::string text, name;   // its name in the clause (empty: it is not locked)
        Names locks;              // the relations it reads
    };
    const std::vector<Item> items = {
        {"t1", "t1", {"t1"}},
        {"t2 b", "b", {"t2"}},
        {"(SELECT id FROM t3) s", "s", {"t3"}},
        {"vi", "vi", {"vi", "t4"}},
        {"generate_series(1, 4) g(id)", "", {}},
        {"w", "", {}},
    };
    const Names rels = {"t1", "t2", "t3", "t4", "vi"};
    const Names strengths = {"", "FOR KEY SHARE", "FOR SHARE", "FOR NO KEY UPDATE", "FOR UPDATE"}, waits = {"", " SKIP LOCKED", " NOWAIT"};
    for (auto kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-l3-locks-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::optional<Database> db;
        const auto open = [&] {
            db.reset();   // its lock of the file
            auto d = Database::open(path.string(), kind);
            REQUIRE(d);
            db.emplace(std::move(*d));
        };
        open();
        const auto ok = [&](const std::string& sql) {
            INFO(sql);
            CHECK(run(*db, sql) == "ok");
        };
        const auto def_of = [&](const std::string& view) { return column_of(*db, std::format("SELECT pg_get_viewdef('{}'::regclass)", view)).at(0); };
        ok("CREATE ROLE reader");
        for (const char* t: {"t1", "t2", "t3", "t4", "t5"}) {
            ok(std::format("CREATE TABLE {0} (id int); INSERT INTO {0} SELECT generate_series(1, 4); GRANT SELECT ON {0} TO reader; "
                           "CREATE POLICY r ON {0} FOR SELECT USING (true); CREATE POLICY u ON {0} FOR UPDATE USING (id <= 2); "
                           "ALTER TABLE {0} ENABLE ROW LEVEL SECURITY", t));
        }
        ok("CREATE VIEW vi WITH (security_invoker) AS SELECT id FROM t4; GRANT SELECT ON vi TO reader");
        std::mt19937 rng(20261228);
        const auto any = [&](size_t n) { return size_t(rng() % n); };
        Names defs;
        const int count = 40;
        for (int step = 0; step < count; step++) {
            std::vector<Item> from;
            for (const auto& i: items) {
                if (any(2)) from.push_back(i);
            }
            if (from.empty()) from.push_back(items[any(items.size())]);
            std::ranges::shuffle(from, rng);
            const auto column = [](const Item& i) { return (i.name.empty() ? i.text.starts_with("w") ? "w" : "g" : i.name) + ".id"; };
            std::string sql = "WITH w AS (SELECT id FROM t5) SELECT " + column(from[0]) + " FROM ", where;
            for (size_t i = 0; i < from.size(); i++) {
                sql += (i ? ", " : "") + from[i].text;
                if (i) where += (i > 1 ? " AND " : " WHERE ") + column(from[0]) + " = " + column(from[i]);
            }
            sql += where;
            struct Lock {
                const Item* item;
                size_t strength, wait;
            };
            std::vector<Lock> locks;
            for (size_t c = 0, n = 1 + any(3); c < n; c++) {
                const size_t strength = 1 + any(4), wait = any(3);
                std::vector<const Item*> of;
                for (const auto& i: from) {
                    if (!i.name.empty() && any(2)) of.push_back(&i);
                }
                std::ranges::shuffle(of, rng);
                sql += " " + strengths[strength];
                for (size_t i = 0; i < of.size(); i++) sql += (i ? ", " : " OF ") + of[i]->name;
                sql += waits[wait];
                if (of.empty()) {
                    for (const auto& i: from) {
                        if (!i.name.empty()) of.push_back(&i);
                    }
                }
                for (const Item* i: of) {
                    const auto it = std::ranges::find(locks, i, &Lock::item);
                    if (it == locks.end()) locks.push_back({i, strength, wait});
                    else *it = {i, std::max(it->strength, strength), std::max(it->wait, wait)};
                }
            }
            INFO("step " << step << ": " << sql);
            const auto clauses = [&](const std::string& t1) {
                std::string r;
                for (const auto& l: locks) r += "\n " + strengths[l.strength] + " OF " + (l.item->name == "t1" ? t1 : l.item->name) + waits[l.wait];
                return r + ";";
            };
            const auto has_clauses = [&](const std::string& def, const std::string& t1) {
                const auto at = def.find("\n FOR ");
                return (at == std::string::npos ? ";" : def.substr(at)) == clauses(t1);
            };
            const std::string view = std::format("v{}", step), fn = std::format("f{}", step);
            ok(std::format("CREATE VIEW {} AS {}", view, sql));
            ok(std::format("CREATE FUNCTION {}() RETURNS SETOF int LANGUAGE sql BEGIN ATOMIC {}; END", fn, sql));
            defs.push_back(def_of(view));
            INFO(defs.back());
            CHECK(has_clauses(defs.back(), "t1"));
            ok("CREATE VIEW copy AS " + defs.back());
            CHECK(def_of("copy") == defs.back());
            ok("DROP VIEW copy");

            // The rights: UPDATE of some of the relations.
            Names needed, granted;
            for (const auto& l: locks) needed.insert(needed.end(), l.item->locks.begin(), l.item->locks.end());
            for (const auto& r: rels) {
                if (std::ranges::contains(needed, r) ? any(8) != 0 : any(2) != 0) granted.push_back(r);
            }
            for (const auto& r: granted) ok(std::format("GRANT UPDATE ON {} TO reader", r));
            const bool allowed = std::ranges::all_of(needed, [&](const auto& r) { return std::ranges::contains(granted, r); });
            const std::string rows = needed.empty() ? "4" : "2";
            const auto asked = [&](const std::string& q) {
                ok("SET ROLE reader");
                const auto state = run(*db, q);
                CHECK(state == (allowed ? "ok" : "42501"));
                if (state == "ok") CHECK(column_of(*db, q) == Names{rows});
                ok("RESET ROLE");
            };
            asked(std::format("SELECT count(*) FROM ({}) q", sql));
            asked(std::format("SELECT count(*) FROM {}()", fn));
            ok("ALTER TABLE t1 RENAME TO n1");
            CHECK(has_clauses(def_of(view), "n1"));
            asked(std::format("SELECT count(*) FROM {}()", fn));
            ok("ALTER TABLE n1 RENAME TO t1");
            for (const auto& r: granted) ok(std::format("REVOKE UPDATE ON {} FROM reader", r));
        }
        // A set operation's clause is of both its sides.
        const std::string both = "SELECT id FROM t1 UNION ALL SELECT id FROM t2 FOR SHARE NOWAIT";
        ok("CREATE VIEW u AS " + both);
        defs.push_back(def_of("u"));
        CHECK(defs.back().ends_with("\n FOR SHARE NOWAIT;"));
        ok("SET ROLE reader");
        CHECK(run(*db, both) == "42501");
        ok("RESET ROLE; GRANT UPDATE ON t1, t2 TO reader; SET ROLE reader");
        CHECK(column_of(*db, both) == Names{"1", "2", "1", "2"});
        ok("RESET ROLE");
        // What a clause does not name.
        CHECK(run(*db, "SELECT 1 FROM t1 a FOR UPDATE OF t1") == "42P01");
        CHECK(run(*db, "SELECT 1 FROM t1 a WHERE EXISTS (SELECT 1 FROM t2 FOR UPDATE OF a)") == "42P01");
        CHECK(run(*db, "SELECT 1 FROM t1 FOR UPDATE OF public.t1") == "42601");
        CHECK(run(*db, "SELECT 1 FROM generate_series(1, 2) g FOR UPDATE OF g") == "0A000");
        CHECK(run(*db, "WITH w AS (SELECT 1) SELECT 1 FROM w FOR UPDATE OF w") == "0A000");
        // The clauses are kept over a reopen.
        REQUIRE(db->close());
        open();
        for (int i = 0; i < count; i++) CHECK(def_of(std::format("v{}", i)) == defs[size_t(i)]);
        CHECK(def_of("u") == defs.back());
        REQUIRE(db->close());
        db.reset();
        std::filesystem::remove(path, ec);
    }
}

// S20: a tree made before it has the mark of a locking clause alone: FOR UPDATE of every range.
TEST_CASE("sql l3: S20, a tree with the mark alone", "[sql][l3]")
{
    auto db = Database::open();
    REQUIRE(db);
    REQUIRE(run(*db, "CREATE TABLE a (x int); CREATE TABLE b (x int)") == "ok");
    std::vector<ast::RowLock> now, before;
    Binder::check_resolutions = true;
    Binder::resolutions_seen = [&](QueryRef q, const Resolutions& rec, const Catalog& cat) {
        if (!q.locking()) return;
        l3::Scope sc;
        sc.cat = &cat;
        sc.rec = &rec;
        auto doc = l3::query_of(q, sc);
        if (!doc) return;
        if (auto r = l3::query_ast(*doc, sc)) now = (*r)->locks;
        const auto root = ir::l3::Query::view(doc->root_object());
        auto old = ir::l3::Query::make(*doc);
        if (!root || !old || !old->set_targets(*root->targets()) || !old->set_ranges(*root->ranges()) || !old->set_locking(uint8_t(1))) return;
        doc->set_root(old->idl_map_.to_anyval());
        if (auto r = l3::query_ast(*doc, sc)) before = (*r)->locks;
    };
    const auto r = run(*db, "SELECT a.x FROM a, b FOR SHARE OF b NOWAIT");
    Binder::resolutions_seen = nullptr;
    Binder::check_resolutions = false;
    CHECK(r == "ok");
    CHECK(now == std::vector{ast::RowLock{2, 2, {{"public", "b"}}}});
    CHECK(before == std::vector{ast::RowLock{4, 0, {}}});
}
