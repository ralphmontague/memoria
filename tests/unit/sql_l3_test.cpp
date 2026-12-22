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
