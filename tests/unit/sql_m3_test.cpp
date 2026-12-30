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

// M3 (docs/sql-stored-queries-design.md): stored queries as resolved trees.

#include "../../dsl-engine/sql/lib/analyze/analyze.hpp"
#include "../../dsl-engine/sql/lib/analyze/l3.hpp"
#include "sql_corpus.hpp"

#include <memoria/sql/database.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/parser.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <unistd.h>

using namespace memoria::sql;


// Q1 (Q-D1), the record's law: each query of the corpus bound (a statement's, a view's,
// a subquery's) has each name the binder resolved in the binder's record. The corpus's
// statements run in order, a file in a database of its own; a statement's own errors
// are the corpus's; the law's are XX000 "M3 Q1: ...".
TEST_CASE("sql m3: Q1 and Q2, the binder's record holds each name it resolved; each query's tree reads back as itself", "[sql][m3]")
{
    struct Flag {
        Flag() { Binder::check_resolutions = true; }
        ~Flag() { Binder::check_resolutions = false; }
    } flag;
    size_t files = 0, run = 0, ok = 0;
    std::map<std::string, std::string> misses;   // the miss: the first statement of it
    std::map<std::string, std::string> broken;   // Q2's: the round trip's failure, the first statement of it
    std::map<std::string, size_t> skipped;       // Q2's: what the tree does not hold, how often
    Binder::round_trips = 0;
    Binder::round_trip_skipped = [&](std::string_view m) { skipped[std::string(m)]++; };
    // MEMORIA_M3_ERRORS=<file>: each statement's error (file, SQLSTATE, message), to compare runs.
    std::unique_ptr<std::ofstream> errors_out;
    if (const char* f = std::getenv("MEMORIA_M3_ERRORS"); f && *f) errors_out = std::make_unique<std::ofstream>(f);
    for (const auto& e: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (e.path().extension() != ".sql") continue;
        files++;
        std::ifstream in(e.path());
        std::stringstream ss;
        ss << in.rdbuf();
        auto db = Database::open();
        REQUIRE(db);
        for (const auto& st: sql_corpus::statements(ss.str())) {
            if (!parse_sql(st)) continue;
            run++;
            auto r = db->exec(st);
            if (r) {
                ok++;
                continue;
            }
            const std::string m = sql_message(r.error());
            if (errors_out) *errors_out << e.path().filename().string() << "\t" << sqlstate(r.error()) << "\t" << m << "\n";
            if (m.starts_with("M3 Q1:")) {
                const std::string what = m.substr(m.find("misses ") + 7);
                misses.try_emplace(what.substr(0, what.rfind(" at ")), e.path().filename().string() + ": " + st);
            }
            else if (m.find("M3 Q") != std::string::npos) {   // the laws' (Q2, Q2b, Q4); also one wrapped in another's message
                broken.try_emplace(m.substr(0, 300), e.path().filename().string() + ": " + st);
            }
        }
    }
    Binder::round_trip_skipped = nullptr;
    std::string skips;
    for (const auto& [what, n]: skipped) skips += std::format("\n  {} x {}", n, what);
    for (const auto& [what, where]: misses) UNSCOPED_INFO(what << "\n    " << where.substr(0, 300));
    CHECK(misses.empty());
    for (const auto& [what, where]: broken) UNSCOPED_INFO(what << "\n    " << where.substr(0, 600));
    CHECK(broken.empty());
    CHECK(files > 100);
    WARN(std::format("sql m3 Q1: {} files, {} statements run, {} without error; {} names missed", files, run, ok, misses.size()));
    WARN(std::format("sql m3 Q2: {} queries read back as themselves, {} kinds broken; not held:{}", size_t(Binder::round_trips), broken.size(),
                     skips));
}

// Q1: the record's entries: a column's level and FROM item (an outer level's for a
// correlated one), a relation's RID, a user function's RID, an output column's ordinal,
// a `*`'s columns (USING's merged one the join's), a whole row's.
TEST_CASE("sql m3: Q1, the record's entries", "[sql][m3]")
{
    using K = Binder::Resolution::K;
    auto db = Database::open();
    REQUIRE(db);
    REQUIRE(db->exec("CREATE TABLE t (a int, b int); CREATE TABLE u (a int, c int); "
                     "CREATE FUNCTION f(x int) RETURNS int LANGUAGE sql AS 'SELECT x + 1'"));
    // The ASTs are the binder's while it binds: the checks run in the hook, before they go.
    std::vector<std::string> failed;
    auto check = [&](bool ok, std::string what) {
        if (!ok) failed.push_back(std::move(what));
    };
    Binder::check_resolutions = true;
    int seen = 0;
    // B3d3: the query a QueryRef (the parse's an L2 one), the record's keys its nodes' id()s.
    Binder::resolutions_seen = [&](QueryRef q, const Binder::Resolutions& rec, const Catalog&) {
        auto get = [&](const void* n) -> const Binder::Resolution* {
            auto it = rec.nodes.find(n);
            return it == rec.nodes.end() ? nullptr : &it->second;
        };
        if (q.items().size() == 3 && q.from().size() == 1 && q.from()[0].name() == "t") {
            seen++;
            const void* tr = q.from()[0].id();
            auto rt = get(tr);
            check(rt && rt->kind == K::relation && rt->rid != 0, "FROM t: its RID");
            auto tb = get(q.items()[0].expr().id());
            check(tb && tb->kind == K::column && tb->col == 1 && tb->level == q.id() && tb->range == tr, "t.b: t's column 1");
            const QueryRef sq = q.items()[1].expr().query();
            const ExprRef eq = sq.where();
            auto ua = get(eq.args()[0].id());
            check(ua && ua->kind == K::column && ua->col == 0 && ua->level == sq.id() && ua->range == sq.from()[0].id(), "u.a: u's column 0");
            auto ta = get(eq.args()[1].id());
            check(ta && ta->kind == K::column && ta->col == 0 && ta->level == q.id() && ta->range == tr, "t.a: the outer level's t's column 0");
            auto c = get(sq.items()[0].expr().id());
            check(c && c->col == 1 && c->level == sq.id(), "c: u's column 1");
            auto f = get(q.items()[2].expr().id());
            check(f && f->kind == K::function && f->rid != 0, "f(b): f's RID");
            auto b = get(q.items()[2].expr().args()[0].id());
            check(b && b->col == 1 && b->range == tr, "f's argument b: t's column 1");
            auto o = get(q.order()[0].expr().id());
            check(o && o->kind == K::output && o->col == 0 && o->level == q.id(), "ORDER BY b: the output column 0");
        }
        if (q.items().size() == 1 && q.items()[0].star() && q.from().size() == 1 && q.from()[0].kind() == ast::TableRef::K::join) {
            seen++;
            const RangeRef j = q.from()[0];
            auto it = rec.stars.find(q.items()[0].id());
            check(it != rec.stars.end() && it->second.size() == 3, "*: three columns");
            if (it != rec.stars.end() && it->second.size() == 3) {
                const auto& v = it->second;
                check(v[0].range == j.id() && v[0].col == 0, "*: USING's a, the join's");
                check(v[1].range == j.left().id() && v[1].col == 1, "*: t.b");
                check(v[2].range == j.right().id() && v[2].col == 1, "*: u.c");
            }
            check(get(j.left().id()) && get(j.right().id()), "the join's tables");
        }
        if (q.items().size() == 1 && !q.items()[0].star() && q.from().size() == 1 && q.from()[0].name() == "u") {
            seen++;
            auto w = get(q.items()[0].expr().id());
            check(w && w->kind == K::column && w->col == -1 && w->range == q.from()[0].id(), "u: its whole row");
        }
    };
    auto r1 = db->exec("SELECT t.b, (SELECT c FROM u WHERE u.a = t.a), f(b) FROM t ORDER BY b");
    auto r2 = db->exec("SELECT * FROM t FULL JOIN u USING (a)");
    auto r3 = db->exec("SELECT u FROM u");
    Binder::resolutions_seen = nullptr;
    Binder::check_resolutions = false;
    for (const auto* r: {&r1, &r2, &r3}) {
        if (!*r) UNSCOPED_INFO(sql_message(r->error()));
    }
    CHECK(r1);
    CHECK(r2);
    CHECK(r3);
    CHECK(seen >= 3);   // a statement may be bound again, when the catalog is newer
    for (const auto& f: failed) UNSCOPED_INFO(f);
    CHECK(failed.empty());
}

// Q2 with S8: a relation's name in a constant is kept with its schema however the query writes
// it, and the tree read back is the query still (the corpus's test above is one of L3's).
TEST_CASE("sql m3: Q2, a query's regclass constants read back as the relations they name", "[sql][m3]")
{
    struct Flag {
        Flag() { Binder::check_resolutions = true; }
        ~Flag() { Binder::check_resolutions = false; }
    } flag;
    auto db = Database::open();
    REQUIRE(db);
    REQUIRE(db->exec("CREATE SCHEMA z; CREATE TABLE t (a int); CREATE TABLE z.t (a int); CREATE TABLE \"T'x\" (a int); CREATE SEQUENCE s"));
    for (const char* path: {"public", "z, public", ""}) {
        REQUIRE(db->exec(std::format("SET search_path TO {}", *path ? path : "''")));
        for (const char* q: {
                 "SELECT attname FROM pg_attribute WHERE attrelid = 'public.t'::regclass AND attnum > 0",
                 "SELECT 'z.t'::regclass, 'public.t'::regclass::oid, nextval('public.s')",
                 "SELECT 't'::regclass, 's'::regclass, nextval('s'), currval('s'::regclass), '\"T''x\"'::regclass",
                 "SELECT attname FROM pg_attribute WHERE attrelid IN ('t'::regclass, '\"T''x\"'::regclass)",
             }) {
            INFO(path << ": " << q);
            const size_t before = Binder::round_trips;
            auto r = db->exec(q);
            if (!*path && std::string_view(q).find("'t'") != std::string_view::npos) {
                CHECK((!r && sqlstate(r.error()) == "42P01"));   // no such relation on an empty path
                continue;
            }
            if (!r) FAIL_CHECK(sql_message(r.error()));
            CHECK(Binder::round_trips > before);
        }
    }
    // A policy's expressions, by their own law (Q4).
    REQUIRE(db->exec("SET search_path TO z, public"));
    auto r = db->exec("CREATE POLICY po ON z.t USING (a > 0 AND 's'::regclass IS NOT NULL) WITH CHECK ('t'::regclass IS NOT NULL)");
    if (!r) FAIL_CHECK(sql_message(r.error()));
}

// Q1: a named window no OVER uses is bound, as PostgreSQL's transformWindowDefinitions
// binds each: an unknown column in it is an error (it was ignored), a known one is read.
TEST_CASE("sql m3: Q1, an unused named window is bound", "[sql][m3]")
{
    auto db = Database::open();
    REQUIRE(db);
    REQUIRE(db->exec("CREATE TABLE w (g int, v int); INSERT INTO w VALUES (1, 10), (2, 20)"));
    auto bad = db->exec("SELECT g FROM w WINDOW unused AS (PARTITION BY nosuch)");
    REQUIRE(!bad);
    CHECK(sqlstate(bad.error()) == "42703");
    CHECK(sql_message(bad.error()) == "column \"nosuch\" does not exist");
    auto bad2 = db->exec("SELECT g FROM w WINDOW unused AS (ORDER BY rank() OVER ())");
    REQUIRE(!bad2);
    CHECK(sql_message(bad2.error()) == "window functions are not allowed in window definitions");
    auto ok = db->exec("SELECT g, sum(v) OVER w FROM w WINDOW w AS (ORDER BY g), unused AS (PARTITION BY v) ORDER BY g");
    REQUIRE(ok);
}

// Q2: a query's tree. A correlated column is a Var a level up; a table's column is its
// attnum (a dropped column before it keeps its number); a user function's call holds its
// RID; the output names are the binder's.
TEST_CASE("sql m3: Q2, a query's tree", "[sql][m3]")
{
    namespace ir = memoria::sql::ir::l3;
    auto db = Database::open();
    REQUIRE(db);
    REQUIRE(db->exec("CREATE TABLE t (x int, a int, b int); ALTER TABLE t DROP COLUMN x; CREATE TABLE u (a int, c int); "
                     "CREATE FUNCTION f(x int) RETURNS int LANGUAGE sql AS 'SELECT x + 1'"));
    std::vector<std::string> failed;
    auto check = [&](bool ok, std::string what) {
        if (!ok) failed.push_back(std::move(what));
    };
    int seen = 0;
    Binder::check_resolutions = true;
    Binder::resolutions_seen = [&](QueryRef q, const Resolutions& rec, const Catalog& cat) {
        if (!(q.items().size() == 3 && q.from().size() == 1 && q.from()[0].name() == "t")) return;
        seen++;
        l3::Scope sc;
        sc.cat = &cat;
        sc.rec = &rec;
        auto doc = l3::query_of(q, sc);
        check(bool(doc), "the query's tree");
        if (!doc) return;
        auto root = ir::Query::view(doc->root_object());
        check(bool(root), "its root a Query");
        if (!root) return;
        auto ts = root->targets();
        check(ts && ts->size() == 3, "three targets");
        if (!ts || ts->size() != 3) return;
        // (get_if points into the sum it is called on.)
        const auto e0 = (*ts)[0].expr(), e1 = (*ts)[1].expr(), e2 = (*ts)[2].expr();
        auto b = e0.get_if<ir::Var>();
        check(b && !b->up() && b->range() == 0 && b->attno() == 3, "t.b: range 0, attnum 3 (x dropped)");
        check((*ts)[0].name() == "b", "t.b's name");
        check((*ts)[2].name() == "f", "f(b)'s name");
        auto sl = e1.get_if<ir::SubLink>();
        check(sl && sl->kind() == 2, "a scalar subquery");
        if (sl) {
            auto cond = sl->query().cond();
            auto eq = cond ? cond->get_if<ir::Binary>() : nullptr;
            const auto lhs = eq ? eq->lhs() : ir::Expr(), rhs = eq ? eq->rhs() : ir::Expr();
            auto ua = lhs.get_if<ir::Var>();
            auto ta = rhs.get_if<ir::Var>();
            check(ua && !ua->up() && ua->attno() == 1, "u.a: this level's, attnum 1");
            check(ta && ta->up() == 1u && ta->range() == 0 && ta->attno() == 2, "t.a: a level up, attnum 2");
        }
        auto fc = e2.get_if<ir::Func>();
        check(fc && fc->fn_rid().has_value(), "f(b): f's RID");
        auto rs = root->ranges();
        check(rs && rs->size() == 1, "FROM t: one range");
        const auto range = (*rs)[0];   // get_if refers into the sum
        check(range.get_if<ir::RelRange>(), "FROM t: a RelRange");
        // Read back: the AST names t.b and the outer t.a by their names now.
        auto back = l3::query_ast(*doc, sc);
        check(back && (*back)->items.size() == 3 && (*back)->items[0].expr->qual() == "public.t" && (*back)->items[0].expr->text() == "b",
              "read back: public.t.b");
    };
    auto r = db->exec("SELECT t.b, (SELECT c FROM u WHERE u.a = t.a), f(b) FROM t");
    Binder::resolutions_seen = nullptr;
    Binder::check_resolutions = false;
    CHECK(r);
    CHECK(seen == 1);
    for (const auto& f: failed) UNSCOPED_INFO(f);
    CHECK(failed.empty());
}

// Q2: queries of each kind the tree holds read back as themselves (Q-L1, the law of the
// corpus test, here on its own).
TEST_CASE("sql m3: Q2, queries read back as themselves", "[sql][m3]")
{
    auto db = Database::open();
    REQUIRE(db);
    REQUIRE(db->exec("CREATE TABLE t (a int, b text); CREATE TABLE u (a int, c int); INSERT INTO t VALUES (1, 'x'), (2, 'y'); "
                     "INSERT INTO u VALUES (1, 10), (3, 30); "
                     "CREATE FUNCTION vsum(VARIADIC xs int[]) RETURNS int LANGUAGE sql AS 'SELECT sum(x)::int FROM unnest(xs) x'; "
                     "CREATE TYPE pt AS (k int, v text); CREATE FUNCTION pk(r pt) RETURNS int LANGUAGE sql AS 'SELECT r.k + ($1).k'"));
    const std::vector<std::string> queries = {
        "SELECT * FROM t FULL JOIN u USING (a) ORDER BY a",
        "SELECT t.a, count(*) FILTER (WHERE c > 5) FROM t LEFT JOIN u ON u.a = t.a GROUP BY t.a ORDER BY 1",
        "SELECT a, sum(a) OVER w, rank() OVER (ORDER BY b DESC) FROM t WINDOW w AS (ORDER BY a ROWS BETWEEN 1 PRECEDING AND CURRENT ROW)",
        "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 3) SELECT * FROM r",
        "SELECT a FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.a = t.a) OR a IN (SELECT c FROM u) OR a = ANY (SELECT c FROM u)",
        "SELECT x.* FROM (SELECT a, b FROM t) x, LATERAL (SELECT x.a + 1 AS y) l",
        "SELECT * FROM unnest(ARRAY[1, 2], ARRAY['a', 'b']) WITH ORDINALITY",
        "SELECT a FROM t UNION SELECT c FROM u ORDER BY a LIMIT 3",
        "SELECT ARRAY(SELECT c FROM u ORDER BY c), (SELECT max(c) FROM u WHERE u.a < t.a) FROM t",
        "SELECT g, count(*) FROM (VALUES (1), (2), (2)) v(g) GROUP BY ROLLUP (g)",
        "SELECT t, t.tableoid::regclass FROM t",
        // Q8c: JSON_TABLE.
        "SELECT * FROM JSON_TABLE(jsonb '[{\"a\": 1}, {\"a\": 2}]', '$[*]' COLUMNS (n FOR ORDINALITY, a int, b text PATH '$.a', e boolean EXISTS PATH '$.a')) j",
        "SELECT j.x, l.y FROM JSON_TABLE(jsonb '[1, 2, 3]', '$[*] ? (@ > $k)' AS p PASSING 1 AS k COLUMNS (v int PATH '$')) AS j (x), "
        "LATERAL (SELECT j.x + 1 AS y) l",
        "SELECT * FROM JSON_TABLE(jsonb '{\"a\": [{\"k\": 1, \"b\": [1, 2]}, {\"k\": 2, \"b\": []}]}', '$.a[*]' COLUMNS (k int, "
        "NESTED PATH '$.b[*]' AS q COLUMNS (i FOR ORDINALITY, b int PATH '$'), NESTED '$.b' COLUMNS (w jsonb PATH '$'))) j",
        "SELECT * FROM JSON_TABLE(jsonb '{\"a\": \"x\", \"b\": [1]}', '$' COLUMNS (a int PATH '$.a' DEFAULT 5 ON EMPTY DEFAULT 1 + 1 ON ERROR, "
        "b text FORMAT JSON PATH '$.b' WITH CONDITIONAL WRAPPER KEEP QUOTES, c text FORMAT JSON PATH '$.a' OMIT QUOTES, "
        "z int PATH '$.z' NULL ON EMPTY, u boolean EXISTS PATH '$.u' UNKNOWN ON ERROR) EMPTY ON ERROR) j",
        "SELECT t.a, j.v FROM t, JSON_TABLE(to_jsonb(ARRAY[t.a, t.a + 1]), '$[*]' COLUMNS (v int PATH '$')) j WHERE j.v > t.a",
        // Q2b: what the printer quotes, spells or keeps.
        "SELECT \"Mixed\".\"select\", \"Mixed\".\"Upper\" FROM (SELECT 1 AS \"select\", 2 AS \"Upper\") \"Mixed\"",
        "SELECT -5, 1.5e3, 'it''s', B'0101', X'1F', true, NULL::int, DATE '2026-12-22', interval '1 day'",
        "SELECT b COLLATE \"C\", b LIKE 'x!%' ESCAPE '!', a IS DISTINCT FROM 2, a NOT BETWEEN SYMMETRIC 3 AND 1 FROM t",
        "SELECT CASE a WHEN 1 THEN 'one' ELSE 'other' END, CASE WHEN a > 1 THEN b END, (ARRAY[1, 2, 3])[2:3] FROM t",
        "SELECT DISTINCT ON (a) a, b FROM t ORDER BY a, b DESC NULLS LAST",
        "SELECT a FROM t ORDER BY a FETCH FIRST 1 ROWS WITH TIES",
        "SELECT a, b, count(*) FROM t GROUP BY GROUPING SETS ((a), (a, b), ())",
        "SELECT sum(a) OVER (PARTITION BY b ORDER BY a GROUPS BETWEEN 1 PRECEDING AND UNBOUNDED FOLLOWING EXCLUDE TIES) FROM t",
        "SELECT string_agg(b, ',' ORDER BY b DESC), array_agg(DISTINCT a) FROM t",
        "SELECT vsum(VARIADIC ARRAY[1, 2]), vsum(1, 2), make_interval(days => 2), CURRENT_DATE IS NOT NULL",
        "SELECT * FROM t ORDER BY a OFFSET 1 LIMIT 1",
        "SELECT * FROM (VALUES (1, 'a'), (2, 'b')) AS v(n, s) WHERE (n, s) IN (VALUES (1, 'a'))",
        "SELECT * FROM t NATURAL JOIN u",
        "SELECT * FROM generate_series(1, 2) g CROSS JOIN LATERAL (SELECT g + 1 AS h) x",
        "SELECT x.a FROM (SELECT 1 AS a, 2 AS a) x(a, b)",
        "(SELECT a FROM t EXCEPT ALL SELECT c FROM u) INTERSECT SELECT 1",
        "SELECT a, b, count(*), grouping(b, a) FROM t GROUP BY CUBE (a, b)",
        "SELECT a, count(*) FROM t GROUP BY a, ROLLUP (b) HAVING count(*) > 0",
        "SELECT a FROM t WHERE a OPERATOR(pg_catalog.=) 1",
        "SELECT (ARRAY[ROW(1, 'x')::pt])[1].k, ((ARRAY[ROW(1, 'x')::pt])[1]).k",
        "SELECT pk(ROW(1, 'x')::pt)",
        "SELECT b SIMILAR TO 'x%' FROM t",
        // SQL/JSON.
        "SELECT JSON_OBJECT('a' : a, 'b' VALUE b ABSENT ON NULL WITH UNIQUE KEYS RETURNING jsonb), JSON_ARRAY(a, b NULL ON NULL) FROM t",
        "SELECT JSON_OBJECTAGG(b : a), JSON_ARRAYAGG(a ORDER BY a DESC RETURNING jsonb) FILTER (WHERE a > 0) FROM t",
        "SELECT JSON_ARRAY(SELECT a FROM t), JSON('{\"x\": 1}' WITH UNIQUE KEYS), JSON_SCALAR(1), JSON_SERIALIZE('[1]'::json RETURNING text)",
        "SELECT JSON_QUERY('{\"a\": [1, 2]}'::jsonb, '$.a' RETURNING jsonb WITH CONDITIONAL WRAPPER KEEP QUOTES EMPTY ARRAY ON EMPTY ERROR ON ERROR)",
        "SELECT JSON_VALUE('{\"a\": 1}'::jsonb, '$.a + $x' PASSING 2 AS x RETURNING int DEFAULT 0 ON ERROR), "
        "JSON_EXISTS('{\"a\": 1}'::jsonb, '$.a' FALSE ON ERROR), '{}' IS JSON OBJECT, '[]' IS NOT JSON SCALAR",
    };
    Binder::check_resolutions = true;
    Binder::round_trips = 0;
    std::vector<std::string> skipped;
    Binder::round_trip_skipped = [&](std::string_view m) { skipped.emplace_back(m); };
    std::vector<std::string> failed;
    for (const auto& q: queries) {
        auto r = db->exec(q);
        if (!r) failed.push_back(q + ": " + sql_message(r.error()));
    }
    Binder::round_trip_skipped = nullptr;
    Binder::check_resolutions = false;
    for (const auto& f: failed) UNSCOPED_INFO(f);
    CHECK(failed.empty());
    for (const auto& f: skipped) UNSCOPED_INFO(f);
    CHECK(skipped.empty());
    CHECK(Binder::round_trips >= queries.size());
}

namespace {

std::vector<std::string> q3_rows(Database& db, std::string_view text)
{
    auto st = db.prepare(text);
    if (!st) FAIL(std::string(text) + ": " + memoria::to_string(st.error()));
    std::vector<std::string> r;
    while (true) {
        auto more = st->step();
        if (!more) FAIL(std::string(text) + ": " + memoria::to_string(more.error()));
        if (!*more) break;
        std::string line;
        for (size_t c = 0; c < st->column_count(); c++) line += (c ? "|" : "") + format(st->column(c)).value_or("NULL");
        r.push_back(line);
    }
    return r;
}

void q3_exec(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    if (!r) FAIL(std::string(text) + ": " + memoria::to_string(r.error()));
}

}   // namespace

// Q3: a view is its tree. A rename of a table, a column or a function it names is
// followed (its text printed from the tree with the new names; its columns' names as
// at its CREATE), and the view is made from its tree again when the store opens.
TEST_CASE("sql m3: Q3, a view follows renames by its tree, across an open (Q3a, Q3b)", "[sql][m3]")
{
    for (StoreKind kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-m3-q3-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            q3_exec(*db, "CREATE TABLE t (a int, b text); INSERT INTO t VALUES (1, 'x'), (2, 'z')");
            q3_exec(*db, "CREATE FUNCTION f(x int) RETURNS int LANGUAGE sql AS 'SELECT x * 10'");
            q3_exec(*db, "CREATE VIEW v AS SELECT a, f(a) AS fa, b, (SELECT count(*) FROM t s WHERE s.a <= t.a) AS n FROM t WHERE b <> 'z'");
            q3_exec(*db, "CREATE VIEW w AS SELECT * FROM v");
            q3_exec(*db, "CREATE MATERIALIZED VIEW mv AS SELECT a, f(a) AS fa FROM t WHERE b <> 'z' WITH NO DATA");
            q3_exec(*db, "ALTER TABLE t RENAME COLUMN a TO aa");
            q3_exec(*db, "ALTER TABLE t RENAME TO t2");
            q3_exec(*db, "ALTER FUNCTION f(int) RENAME TO g");
            q3_exec(*db, "ALTER VIEW v RENAME TO v2");
            CHECK(q3_rows(*db, "SELECT * FROM w") == std::vector<std::string>{"1|10|x|1"});
            const auto def = q3_rows(*db, "SELECT pg_get_viewdef('v2'::regclass)");
            REQUIRE(def.size() == 1);
            INFO(def[0]);
            CHECK(def[0].find("t2") != std::string::npos);
            CHECK(def[0].find("aa") != std::string::npos);
            CHECK(def[0].find("g(") != std::string::npos);
            CHECK(def[0].find(" f(") == std::string::npos);
            const auto wdef = q3_rows(*db, "SELECT pg_get_viewdef('w'::regclass)");
            REQUIRE(wdef.size() == 1);
            CHECK(wdef[0].find("v2") != std::string::npos);
            // Q3b: a materialized view's.
            q3_exec(*db, "REFRESH MATERIALIZED VIEW mv");
            CHECK(q3_rows(*db, "SELECT * FROM mv") == std::vector<std::string>{"1|10"});
            const auto mdef = q3_rows(*db, "SELECT definition FROM pg_matviews WHERE matviewname = 'mv'");
            REQUIRE(mdef.size() == 1);
            INFO(mdef[0]);
            CHECK(mdef[0].find("t2") != std::string::npos);
            CHECK(mdef[0].find("g(") != std::string::npos);
            CHECK(mdef[0].find("NO DATA") == std::string::npos);
        }
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            CHECK(q3_rows(*db, "SELECT * FROM w") == std::vector<std::string>{"1|10|x|1"});
            CHECK(q3_rows(*db, "SELECT attname FROM pg_attribute WHERE attrelid = 'v2'::regclass AND attnum > 0 ORDER BY attnum")
                  == std::vector<std::string>{"a", "fa", "b", "n"});
            q3_exec(*db, "INSERT INTO t2 VALUES (0, 'y')");
            CHECK(q3_rows(*db, "SELECT a, n FROM v2 ORDER BY a") == std::vector<std::string>{"0|1", "1|2"});
            q3_exec(*db, "REFRESH MATERIALIZED VIEW mv");
            CHECK(q3_rows(*db, "SELECT * FROM mv ORDER BY a") == std::vector<std::string>{"0|0", "1|10"});
        }
        std::filesystem::remove(path, ec);
    }
}

// Q4: a policy is its tree. Its table's columns by attnum, at its top and inside its
// subquery; the relations and functions it reads by RID. A column's rename (refused
// before Q4 when a subquery read it), a relation's and a function's are followed, and
// the policy is made from its tree when the store opens.
TEST_CASE("sql m3: Q4, a policy follows renames by its tree, across an open", "[sql][m3]")
{
    for (StoreKind kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-m3-q4-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        const std::vector<std::string> seen{"1|1"};
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            q3_exec(*db, "CREATE TABLE u (o int); INSERT INTO u VALUES (1)");
            q3_exec(*db, "CREATE TABLE t (a int, o int); INSERT INTO t VALUES (1, 1), (2, 2), (3, 1)");
            q3_exec(*db, "CREATE FUNCTION small(x int) RETURNS bool LANGUAGE sql AS 'SELECT x < 3'");
            q3_exec(*db, "CREATE ROLE r1; GRANT SELECT ON t, u TO r1; GRANT EXECUTE ON FUNCTION small(int) TO r1");
            q3_exec(*db, "ALTER TABLE t ENABLE ROW LEVEL SECURITY");
            q3_exec(*db, "CREATE POLICY p ON t USING (EXISTS (SELECT 1 FROM u WHERE u.o = t.o) AND small(a))");
            q3_exec(*db, "ALTER TABLE t RENAME COLUMN o TO owner");
            q3_exec(*db, "ALTER TABLE u RENAME COLUMN o TO uo");
            q3_exec(*db, "ALTER TABLE u RENAME TO users");
            q3_exec(*db, "ALTER FUNCTION small(int) RENAME TO tiny");
            q3_exec(*db, "SET ROLE r1");
            CHECK(q3_rows(*db, "SELECT a, owner FROM t") == seen);
            CHECK(q3_rows(*db, "SELECT x.a, x.owner FROM t AS x") == seen);
            q3_exec(*db, "RESET ROLE");
            const auto qual = q3_rows(*db, "SELECT qual FROM pg_policies WHERE policyname = 'p'");
            REQUIRE(qual.size() == 1);
            INFO(qual[0]);
            CHECK(qual[0].find("users") != std::string::npos);
            CHECK(qual[0].find("uo") != std::string::npos);
            CHECK(qual[0].find("owner") != std::string::npos);
            CHECK(qual[0].find("tiny(") != std::string::npos);
        }
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            q3_exec(*db, "SET ROLE r1");
            CHECK(q3_rows(*db, "SELECT a, owner FROM t") == seen);
        }
        std::filesystem::remove(path, ec);
    }
}

// Q4's law on policies of each kind: the expressions read back from the tree bind as
// the expressions themselves (CREATE POLICY checks it under check_resolutions).
// Q8c: a view and a materialized view over JSON_TABLE follow renames by their trees.
TEST_CASE("sql m3: Q8c, a view over JSON_TABLE follows renames, across an open", "[sql][m3]")
{
    for (StoreKind kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-m3-q8c-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        const std::vector<std::string> rows{"1|1|10", "1|2|20", "2|1|30"};
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            q3_exec(*db, "CREATE TABLE t (id int, doc jsonb, k int); "
                         "INSERT INTO t VALUES (1, '{\"xs\": [{\"v\": 10}, {\"v\": 20}]}', 0), (2, '{\"xs\": [{\"v\": 30}, {\"v\": 5}]}', 7)");
            const std::string q = "SELECT t.id, j.n, j.v FROM t, JSON_TABLE(t.doc, '$.xs[*] ? (@.v > $m)' PASSING t.k AS m "
                                  "COLUMNS (n FOR ORDINALITY, v int PATH '$.v' DEFAULT 0 ON EMPTY)) j";
            q3_exec(*db, "CREATE VIEW v AS " + q);
            q3_exec(*db, "CREATE MATERIALIZED VIEW mv AS " + q + " WITH NO DATA");
            q3_exec(*db, "ALTER TABLE t RENAME COLUMN doc TO body");
            q3_exec(*db, "ALTER TABLE t RENAME COLUMN k TO least");
            q3_exec(*db, "ALTER TABLE t RENAME TO t2");
            q3_exec(*db, "REFRESH MATERIALIZED VIEW mv");
            CHECK(q3_rows(*db, "SELECT * FROM v ORDER BY 1, 2") == rows);
            CHECK(q3_rows(*db, "SELECT * FROM mv ORDER BY 1, 2") == rows);
        }
        auto db = Database::open(path.string(), kind);
        REQUIRE(db);
        CHECK(q3_rows(*db, "SELECT * FROM v ORDER BY 1, 2") == rows);
        q3_exec(*db, "REFRESH MATERIALIZED VIEW mv");
        CHECK(q3_rows(*db, "SELECT * FROM mv ORDER BY 1, 2") == rows);
        const auto def = q3_rows(*db, "SELECT pg_get_viewdef('v'::regclass)");
        REQUIRE(def.size() == 1);
        INFO(def[0]);
        CHECK(def[0].find("body") != std::string::npos);
        CHECK(def[0].find("least") != std::string::npos);
        std::filesystem::remove(path, ec);
    }
}

// Q4: a policy's subquery over the policy's own table, or over a relation of its name in
// another schema: the table's column in it is named beside that range (an alias given it),
// before and after renames and an open.
TEST_CASE("sql m3: Q4, a policy's subquery over a range of its table's name", "[sql][m3]")
{
    const char* dir = std::getenv("TMPDIR");
    const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-m3-q4n-{}.db", ::getpid());
    std::error_code ec;
    std::filesystem::remove(path, ec);
    // The rows a policy lets the role read.
    auto seen = [](Database& db) {
        q3_exec(db, "SET ROLE r");
        auto r = q3_rows(db, "SELECT x FROM d ORDER BY x");
        q3_exec(db, "RESET ROLE");
        return r;
    };
    {
        auto db = Database::open(path.string(), StoreKind::oltp);
        REQUIRE(db);
        q3_exec(*db, "CREATE ROLE r; CREATE SCHEMA s; CREATE TABLE d (x int, y int); CREATE TABLE s.e (x int); GRANT USAGE ON SCHEMA s TO r; "
                     "INSERT INTO d VALUES (1, 1), (2, 5), (3, 3); INSERT INTO s.e VALUES (1), (2); GRANT SELECT ON d, s.e TO r; "
                     "ALTER TABLE d ENABLE ROW LEVEL SECURITY");
        q3_exec(*db, "CREATE POLICY p ON d USING (EXISTS (SELECT 1 FROM s.e o WHERE o.x = d.x AND d.y = d.x))");
        CHECK(seen(*db) == std::vector<std::string>{"1"});
        q3_exec(*db, "ALTER TABLE s.e RENAME TO d");   // a range of the policy's table's name
        CHECK(seen(*db) == std::vector<std::string>{"1"});
        q3_exec(*db, "DROP POLICY p ON d");
        q3_exec(*db, "ALTER TABLE s.d RENAME TO e");
        q3_exec(*db, "CREATE POLICY p ON d USING (EXISTS (SELECT 1 FROM s.e WHERE e.x = d.x AND d.y > d.x))");
        q3_exec(*db, "ALTER TABLE s.e RENAME TO d");
        q3_exec(*db, "ALTER TABLE d RENAME COLUMN y TO yy");
        CHECK(seen(*db) == std::vector<std::string>{"2"});
    }
    auto db = Database::open(path.string(), StoreKind::oltp);
    REQUIRE(db);
    CHECK(seen(*db) == std::vector<std::string>{"2"});
    std::filesystem::remove(path, ec);
}

TEST_CASE("sql m3: Q4, policies read back as themselves", "[sql][m3]")
{
    auto db = Database::open();
    REQUIRE(db);
    q3_exec(*db, "CREATE TABLE uaccount (pguser name, seclv int); CREATE TABLE document (did int, dlevel int, dauthor name, dtitle text)");
    const std::vector<std::string> policies = {
        "CREATE POLICY p1 ON document USING (dlevel <= (SELECT seclv FROM uaccount WHERE pguser = current_user))",
        "CREATE POLICY p2 ON document FOR INSERT WITH CHECK (dauthor = current_user)",
        "CREATE POLICY p3 ON document USING (did % 2 = 0)",
        "CREATE POLICY p4 ON document USING (did IN (SELECT seclv FROM uaccount WHERE dtitle LIKE '%22%'))",
        "CREATE POLICY p5 ON document USING (EXISTS (SELECT 1 FROM uaccount u WHERE u.seclv = document.dlevel))",
        "CREATE POLICY p6 ON document USING (true) WITH CHECK (dlevel > 0)",
    };
    Binder::check_resolutions = true;
    std::vector<std::string> failed;
    for (const auto& q: policies) {
        auto r = db->exec(q);
        if (!r) failed.push_back(q + ": " + sql_message(r.error()));
    }
    Binder::check_resolutions = false;
    for (const auto& f: failed) UNSCOPED_INFO(f);
    CHECK(failed.empty());
}

// Q5: an SQL-standard body follows a rename of a column, of a relation and of a function
// it names, by its tree; and so across an open. Q8: the stored text (prosqlbody) is the
// text its tree prints, from its CREATE on. Q7: pg_get_function_sqlbody and pg_views
// print the trees in ruleutils' layout.
TEST_CASE("sql m3: Q5, a function body follows renames by its tree, across an open", "[sql][m3]")
{
    for (StoreKind kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-m3-q5-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        const std::vector<std::string> seen{"x|2|2|4"};
        const std::string calls = "SELECT fa(1), fb(1), fc(1), fd(2)";
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            q3_exec(*db, "CREATE TABLE t (a int, b text); INSERT INTO t VALUES (1, 'x'), (2, 'y')");
            q3_exec(*db, "CREATE FUNCTION twice(x int) RETURNS int LANGUAGE sql RETURN x * 2");
            q3_exec(*db, "CREATE FUNCTION fa(k int) RETURNS text LANGUAGE sql RETURN (SELECT b FROM t WHERE a = k)");
            q3_exec(*db, "CREATE FUNCTION fb(k int) RETURNS bigint LANGUAGE sql BEGIN ATOMIC SELECT 0; SELECT count(*) FROM t WHERE a >= k; END");
            q3_exec(*db, "CREATE FUNCTION fc(k int) RETURNS int LANGUAGE sql RETURN k   +   1");
            q3_exec(*db, "CREATE FUNCTION fd(k int) RETURNS int LANGUAGE sql RETURN twice(k)");
            q3_exec(*db, "CREATE VIEW w AS SELECT   1 AS one");
            CHECK(q3_rows(*db, calls) == seen);
            q3_exec(*db, "ALTER TABLE t RENAME COLUMN a TO aa");
            q3_exec(*db, "ALTER TABLE t RENAME COLUMN b TO bb");
            q3_exec(*db, "ALTER TABLE t RENAME TO tt");
            q3_exec(*db, "ALTER FUNCTION twice(int) RENAME TO double_it");
            CHECK(q3_rows(*db, calls) == seen);
            const auto src = q3_rows(*db, "SELECT proname || ': ' || prosqlbody FROM pg_proc WHERE proname IN ('fa', 'fb', 'fc', 'fd') ORDER BY 1");
            REQUIRE(src.size() == 4);
            INFO(src[0] + "\n" + src[1] + "\n" + src[2] + "\n" + src[3]);
            CHECK(src[0].find("public.tt.bb") != std::string::npos);
            CHECK(src[0].find("public.tt.aa = $1") != std::string::npos);
            CHECK(src[1].find("FROM public.tt WHERE (public.tt.aa >= $1)") != std::string::npos);
            CHECK(src[2] == "fc: RETURN ($1 + 1)");   // Q8: its tree's text, not the user's
            CHECK(src[3].find("double_it($1)") != std::string::npos);
            const auto ruled = q3_rows(*db, "SELECT proname || ': ' || pg_get_function_sqlbody(oid) FROM pg_proc WHERE proname IN ('fa', 'fb', 'fc', 'fd') ORDER BY 1");
            CHECK(ruled == std::vector<std::string>{"fa: RETURN (SELECT tt.bb AS b FROM tt WHERE (tt.aa = fa.k))",
                                                    "fb: BEGIN ATOMIC\n SELECT 0;\n SELECT count(*) AS count\n    FROM tt\n   WHERE (tt.aa >= fb.k);\nEND",
                                                    "fc: RETURN (k + 1)", "fd: RETURN double_it(k)"});
            CHECK(q3_rows(*db, "SELECT definition FROM pg_views WHERE viewname = 'w'") == std::vector<std::string>{" SELECT 1 AS one;"});
        }
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            CHECK(q3_rows(*db, calls) == seen);
            q3_exec(*db, "ALTER TABLE tt RENAME COLUMN bb TO bbb");
            CHECK(q3_rows(*db, calls) == seen);
            CHECK(q3_rows(*db, "SELECT prosqlbody FROM pg_proc WHERE proname = 'fc'") == std::vector<std::string>{"RETURN ($1 + 1)"});
            CHECK(q3_rows(*db, "SELECT pg_get_function_sqlbody('fc(int)'::regprocedure)") == std::vector<std::string>{"RETURN (k + 1)"});
        }
        std::filesystem::remove(path, ec);
    }
}

// Q5's law on bodies of each kind (under check_resolutions: each statement's Q-L1 and
// Q-L3 as it is bound, the body printed from the tree parsing as as many queries); bodies
// the tree does not hold keep their text and run.
TEST_CASE("sql m3: Q5, bodies read back as themselves", "[sql][m3]")
{
    auto db = Database::open();
    REQUIRE(db);
    q3_exec(*db, "CREATE TABLE t (a int, b text); INSERT INTO t VALUES (1, 'x')");
    q3_exec(*db, "CREATE TYPE pair AS (x int, y int)");
    const std::vector<std::string> fns = {
        "CREATE FUNCTION f1(k int) RETURNS text LANGUAGE sql RETURN (SELECT b FROM t WHERE a = k)",
        "CREATE FUNCTION f2(k int, VARIADIC r int[]) RETURNS int LANGUAGE sql RETURN k + r[1]",
        "CREATE FUNCTION f3(p pair) RETURNS int LANGUAGE sql RETURN p.x + (p).y",
        "CREATE FUNCTION f4(k int) RETURNS SETOF int LANGUAGE sql BEGIN ATOMIC SELECT a FROM t WHERE a > k UNION ALL SELECT k; END",
        "CREATE FUNCTION f5(k int) RETURNS TABLE (x int, y text) LANGUAGE sql BEGIN ATOMIC SELECT a, b FROM t ORDER BY 1 LIMIT k; END",
        "CREATE FUNCTION f6() RETURNS int LANGUAGE sql BEGIN ATOMIC INSERT INTO t VALUES (9, 'z'); SELECT 1; END",   // a write: text
        "CREATE FUNCTION f7(x anyelement) RETURNS anyelement LANGUAGE sql AS 'SELECT x'",                            // quoted: text
        "CREATE FUNCTION f8(k int) RETURNS int LANGUAGE sql RETURN f8.k + $1",
        "CREATE PROCEDURE p1(k int) LANGUAGE sql BEGIN ATOMIC SELECT k; END",
    };
    Binder::check_resolutions = true;
    std::vector<std::string> failed;
    for (const auto& q: fns) {
        auto r = db->exec(q);
        if (!r) failed.push_back(q + ": " + sql_message(r.error()));
    }
    Binder::check_resolutions = false;
    for (const auto& f: failed) UNSCOPED_INFO(f);
    CHECK(failed.empty());
    CHECK(q3_rows(*db, "SELECT f1(1), f2(1, 2), f3(ROW(1, 2)::pair), (SELECT count(*) FROM f4(0)), (SELECT count(*) FROM f5(1)), f7(3), f8(2)") ==
          std::vector<std::string>{"x|3|3|2|1|3|4"});
}

// Q5: a column an SQL-standard body reads is not dropped under it (PostgreSQL's
// prosqlbody dependency): refused, with CASCADE the function dropped; the next rename
// reads every other tree back.
TEST_CASE("sql m3: Q5, a column a body reads is not dropped under it", "[sql][m3]")
{
    auto db = Database::open();
    REQUIRE(db);
    q3_exec(*db, "CREATE TABLE t (a int, b int, c int); CREATE TABLE x (y int)");
    q3_exec(*db, "CREATE FUNCTION f(k int) RETURNS int LANGUAGE sql RETURN (SELECT max(a) FROM t)");
    q3_exec(*db, "CREATE FUNCTION g() RETURNS int LANGUAGE sql BEGIN ATOMIC SELECT max(b) FROM t; END");
    auto r = db->exec("ALTER TABLE t DROP COLUMN a");
    REQUIRE(!r);
    CHECK(sqlstate(r.error()) == "2BP01");
    CHECK(sql_detail(r.error()) == "function f(integer) depends on column a of table t");
    q3_exec(*db, "ALTER TABLE t DROP COLUMN c");   // read by none
    q3_exec(*db, "ALTER TABLE t DROP COLUMN a CASCADE");
    q3_exec(*db, "ALTER TABLE x RENAME TO xx");
    CHECK(q3_rows(*db, "SELECT proname FROM pg_proc WHERE proname IN ('f', 'g')") == std::vector<std::string>{"g"});
    q3_exec(*db, "INSERT INTO t VALUES (5)");
    CHECK(q3_rows(*db, "SELECT g()") == std::vector<std::string>{"5"});
}

// Q6: dependencies from the trees. A body depends on the overload it calls (not every
// function of its name) and on the sequence of its nextval('s'), which follows a rename;
// DROP FUNCTION finds views, materialized views and policies by their trees (and, under
// check_resolutions, finds them alike by binding them: Q-L5); ALTER COLUMN TYPE of a
// column a body reads is refused.
TEST_CASE("sql m3: Q6, dependencies are the trees' objects", "[sql][m3]")
{
    auto db = Database::open();
    REQUIRE(db);
    Binder::check_resolutions = true;
    struct Off {
        ~Off() { Binder::check_resolutions = false; }
    } off;
    q3_exec(*db, "CREATE TABLE t (a int, b int); INSERT INTO t VALUES (1, 2); CREATE SEQUENCE s");
    q3_exec(*db, "CREATE FUNCTION h(x int) RETURNS int LANGUAGE sql RETURN x + 1");
    q3_exec(*db, "CREATE FUNCTION h(x text) RETURNS text LANGUAGE sql RETURN x");
    q3_exec(*db, "CREATE FUNCTION f(k int) RETURNS bigint LANGUAGE sql RETURN nextval('s') + h(k)");
    q3_exec(*db, "CREATE FUNCTION g() RETURNS int LANGUAGE sql RETURN (SELECT max(a) FROM t)");
    q3_exec(*db, "CREATE VIEW v AS SELECT h(a) AS x FROM t");
    q3_exec(*db, "CREATE MATERIALIZED VIEW mv AS SELECT h(b) AS y FROM t");
    q3_exec(*db, "ALTER TABLE t ENABLE ROW LEVEL SECURITY");
    q3_exec(*db, "CREATE POLICY p ON t USING (h(a) > 0 AND EXISTS (SELECT 1 FROM t AS u WHERE u.b = h(t.a)))");
    CHECK(q3_rows(*db, "SELECT f(1)") == std::vector<std::string>{"3"});
    q3_exec(*db, "ALTER SEQUENCE s RENAME TO s2");
    CHECK(q3_rows(*db, "SELECT f(1)") == std::vector<std::string>{"4"});
    CHECK(q3_rows(*db, "SELECT pg_get_function_sqlbody('f'::regproc)") == std::vector<std::string>{"RETURN (nextval('s2'::regclass) + h(k))"});
    q3_exec(*db, "DROP FUNCTION h(text)");   // f calls the other
    auto r = db->exec("DROP FUNCTION h(int)");
    REQUIRE(!r);
    CHECK(sqlstate(r.error()) == "2BP01");
    CHECK(sql_detail(r.error()) == "function f(integer) depends on function h(integer)\n"   // (as PostgreSQL 19 lists them)
                                   "view v depends on function h(integer)\n"
                                   "materialized view mv depends on function h(integer)\n"
                                   "policy p on table t depends on function h(integer)");
    r = db->exec("ALTER TABLE t ALTER COLUMN a TYPE bigint");
    REQUIRE(!r);
    CHECK(sql_message(r.error()) == "cannot alter type of a column used by a function or procedure");
    CHECK(sql_detail(r.error()) == "function g() depends on column \"a\".");
    r = db->exec("DROP SEQUENCE s2");
    REQUIRE(!r);
    CHECK(sql_detail(r.error()) == "function f(integer) depends on sequence s2");
    q3_exec(*db, "DROP FUNCTION h(int) CASCADE");
    CHECK(q3_rows(*db, "SELECT count(*) FROM pg_class WHERE relname IN ('v', 'mv')") == std::vector<std::string>{"0"});
    CHECK(q3_rows(*db, "SELECT count(*) FROM pg_policies") == std::vector<std::string>{"0"});
    CHECK(q3_rows(*db, "SELECT proname FROM pg_proc WHERE proname IN ('f', 'g', 'h')") == std::vector<std::string>{"g"});
}

// Q8: a definition with a tree keeps the text its tree prints, not the user's: its `*`
// its columns, its names qualified; its dependencies are its tree's relations (DROP TABLE
// refuses, CASCADE drops it); a rename reaches it through its tree, and so after an open.
TEST_CASE("sql m3: Q8, a definition's stored text is its tree's", "[sql][m3]")
{
    for (StoreKind kind: {StoreKind::memory, StoreKind::oltp}) {
        const char* dir = std::getenv("TMPDIR");
        const auto path = std::filesystem::path(dir && *dir ? dir : "/tmp") / std::format("sql-m3-q8-{}-{}.db", int(kind), ::getpid());
        std::error_code ec;
        std::filesystem::remove(path, ec);
        const std::vector<std::string> shown{" SELECT a,\n    b\n   FROM t2\n  WHERE (a > 0);"};
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            q3_exec(*db, "CREATE TABLE t (a int, b text); INSERT INTO t VALUES (1, 'x'), (0, 'y')");
            q3_exec(*db, "CREATE VIEW v AS SELECT   *   FROM t WHERE a>0");
            q3_exec(*db, "CREATE MATERIALIZED VIEW mv AS SELECT count(*) AS n FROM v");
            q3_exec(*db, "CREATE FUNCTION f() RETURNS bigint LANGUAGE sql RETURN (SELECT   count(*) FROM v)");
            CHECK(q3_rows(*db, "SELECT prosqlbody FROM pg_proc WHERE proname = 'f'") ==
                  std::vector<std::string>{"RETURN (SELECT count(*) AS count FROM public.v)"});
            auto r = db->exec("DROP TABLE t");
            REQUIRE(!r);
            CHECK(sqlstate(r.error()) == "2BP01");
            q3_exec(*db, "ALTER TABLE t RENAME TO t2");
            q3_exec(*db, "ALTER TABLE t2 ADD COLUMN c int");
            CHECK(q3_rows(*db, "SELECT * FROM v") == std::vector<std::string>{"1|x"});
            CHECK(q3_rows(*db, "SELECT definition FROM pg_views WHERE viewname = 'v'") == shown);
            CHECK(q3_rows(*db, "SELECT f()") == std::vector<std::string>{"1"});
        }
        {
            auto db = Database::open(path.string(), kind);
            REQUIRE(db);
            CHECK(q3_rows(*db, "SELECT * FROM v") == std::vector<std::string>{"1|x"});
            CHECK(q3_rows(*db, "SELECT definition FROM pg_views WHERE viewname = 'v'") == shown);
            q3_exec(*db, "ALTER TABLE t2 RENAME COLUMN a TO aa");
            CHECK(q3_rows(*db, "SELECT * FROM v") == std::vector<std::string>{"1|x"});
            q3_exec(*db, "DROP TABLE t2 CASCADE");
            CHECK(q3_rows(*db, "SELECT count(*) FROM pg_class WHERE relname IN ('v', 'mv')") == std::vector<std::string>{"0"});
        }
        std::filesystem::remove(path, ec);
    }
}
