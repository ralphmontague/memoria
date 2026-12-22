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

ast::ExprP parse(const std::string& e)
{
    auto stmts = parse_sql("SELECT " + e + " FROM t");
    REQUIRE(stmts);
    REQUIRE(stmts->size() == 1);
    auto q = stmts->at(0)->query;
    REQUIRE(q);
    REQUIRE(q->items.size() == 1);
    return q->items[0].expr;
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
    for (const char* x: {"(SELECT 1)", "EXISTS (SELECT 1)", "a IN (SELECT 1)", "$1", "count(*) OVER ()", "row_to_json(t.*)"}) {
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
