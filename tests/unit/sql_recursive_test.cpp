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

// Questions to SQL's WITH RECURSIVE (docs/query-core-design.md, 9, QC3d): a condition from outside gives the rows that it gives when the
// planner does not see it.

#include "../../dsl-engine/sql/lib/analyze/analyze.hpp"

#include <memoria/sql/database.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdlib>
#include <format>
#include <random>
#include <string>
#include <string_view>
#include <vector>

using namespace memoria;
using namespace memoria::sql;

namespace {

void exec(Database& db, const std::string& text)
{
    auto r = db.exec(text);
    if (!r) FAIL(text + ": " + to_string(r.error()));
}

std::vector<std::string> lines(Database& db, const std::string& text)
{
    auto st = db.prepare(text);
    if (!st) return {std::string(sqlstate(st.error())) + ": " + sql_message(st.error())};
    std::vector<std::string> r;
    while (true) {
        auto more = st->step();
        if (!more) return {std::string(sqlstate(more.error())) + ": " + sql_message(more.error())};
        if (!*more) return r;
        std::string& row = r.emplace_back();
        for (int c = 0; c < int(st->column_count()); c++) row += (c ? "," : "") + format(st->column(c)).value_or("NULL");
    }
}

std::string rows(Database& db, const std::string& text, std::string_view between = " ")
{
    std::string r;
    for (const auto& x: lines(db, text)) r += (r.empty() ? "" : std::string(between)) + x;
    return r;
}

std::string plan(Database& db, const std::string& q) { return rows(db, "EXPLAIN " + q, "\n"); }

// `q` has `@x`, `@y` where it names the recursion's columns in a condition: as they are, and where the planner sees no column.
std::string with_columns(std::string q, bool hidden)
{
    for (const std::string c: {"x", "y"}) {
        for (size_t at; (at = q.find("@" + c)) != q.npos;) q.replace(at, 2, hidden ? std::format("coalesce(r.{0}, r.{0})", c) : "r." + c);
    }
    return q;
}

// Whether the recursion is asked, or begins with what is asked for.
enum class How { asked, first, whole };

How how(const std::string& plan)
{
    if (plan.contains("(recursive; asked by")) return How::asked;
    return plan.contains("Recursive Union") ? How::first : How::whole;
}

void law(Database& db, const std::string& q)
{
    const std::string open = with_columns(q, false);
    INFO(open);
    INFO(plan(db, open));
    auto now = lines(db, open), then = lines(db, with_columns(q, true));
    std::ranges::sort(now);
    std::ranges::sort(then);
    CHECK(now == then);
    for (const auto& x: now) CHECK_FALSE(x.starts_with("XX"));
}

void has(Database& db, const std::string& q, std::vector<std::string_view> parts)
{
    const std::string p = plan(db, q);
    INFO(q);
    INFO(p);
    for (std::string_view x: parts) {
        if (x.starts_with("!")) CHECK_FALSE(p.contains(x.substr(1)));
        else CHECK(p.contains(x));
    }
}

const char* const Tables =
    "CREATE TABLE edge(a int, b int, w int); CREATE INDEX ON edge(a); CREATE INDEX ON edge(b);"
    "INSERT INTO edge SELECT g % 40, g * 7 % 41, g % 5 FROM generate_series(1, 60) g;"
    "INSERT INTO edge VALUES (NULL, 3, 1), (4, NULL, 1), (NULL, NULL, 0), (5, 5, 5);"
    "INSERT INTO edge SELECT 1000 + 2 * g, 1001 + 2 * g, 1 FROM generate_series(1, 600) g;"
    "CREATE TABLE emp(id int PRIMARY KEY, boss int, name text NOT NULL); CREATE INDEX ON emp(boss);"
    "INSERT INTO emp SELECT g, nullif(g / 3, 0), 'n' || g % 7 FROM generate_series(1, 2000) g";

const std::string Path = "(WITH RECURSIVE p(x, y) AS (SELECT a, b FROM edge UNION SELECT p.x, e.b FROM p JOIN edge e ON e.a = p.y) SELECT * FROM p) r";
const std::string Under = "(WITH RECURSIVE s(x, y) AS (SELECT id, id FROM emp UNION ALL SELECT s.x, e.id FROM s JOIN emp e ON e.boss = s.y) SELECT * FROM s) r";

}

TEST_CASE("with recursive: a question to a UNION", "[sql][recursive]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, Tables);
    has(*db, "SELECT * FROM " + Path + " WHERE x = 5", {"Relation p[x] (recursive; asked by x)", "Recursion (p[x], ?p[x])", "Index Scan edge (a)", "!Scan edge\n", "!Recursive Union"});
    has(*db, "SELECT * FROM " + Path + " WHERE y = 5", {"Relation p[y] (recursive; asked by y)", "New Rows of ?p[y]"});
    has(*db, "SELECT * FROM " + Path, {"Recursive Union", "!Relation p"});
    has(*db, "SELECT * FROM " + Path + " WHERE x < 5", {"Recursive Union", "!Relation p"});
    for (const char* c: {"@x = 5", "@y = 5", "@x = 5 AND @y = 5", "@x = 4 AND @y > 3", "@x = NULL", "@x IS NULL", "@x = 77", "@y = 3", "@x < 4", "@x = 4 OR @x = 5", "@x IN (4, 5)", "@x = @y"}) {
        law(*db, "SELECT * FROM " + Path + " WHERE " + c);
    }
    // By the rows of others, NULLs and equal ones among them.
    exec(*db, "CREATE TABLE q(v int); INSERT INTO q VALUES (4), (5), (5), (NULL), (77)");
    law(*db, "SELECT q.v, r.* FROM q JOIN " + Path + " ON @x = q.v");
    law(*db, "SELECT q.v, r.* FROM q LEFT JOIN " + Path + " ON @y = q.v");
    law(*db, "SELECT q.v, (SELECT count(*) FROM " + Path + " WHERE @x = q.v) FROM q");
    law(*db, "SELECT q.v FROM q WHERE EXISTS (SELECT FROM " + Path + " WHERE @y = q.v)");
    law(*db, "SELECT q.v FROM q WHERE NOT EXISTS (SELECT FROM " + Path + " WHERE @x = q.v AND @y = q.v)");
    law(*db, "SELECT q.v, r.y IS NULL FROM q, LATERAL (SELECT * FROM " + Path + " WHERE @x = q.v ORDER BY y LIMIT 1) r");
    has(*db, "SELECT (SELECT count(*) FROM " + Path + " WHERE x = q.v) FROM q", {});

    // What the rows of a question rest on has to be the same for the next one.
    for (const std::string& r: {
             std::string("(WITH RECURSIVE p(x, y) AS (SELECT a, b FROM edge UNION SELECT p.x, e.b FROM p JOIN edge e ON e.a = p.y AND random() >= 0) SELECT * FROM p) r"),
             std::string("(WITH RECURSIVE p(x, y) AS (SELECT a, b FROM edge UNION SELECT p.x, e.b FROM p LEFT JOIN edge e ON e.a = p.y) SELECT * FROM p) r"),
             std::string("(WITH RECURSIVE p(x, y) AS (SELECT a, b FROM edge UNION SELECT x, max(b) OVER (PARTITION BY x) FROM (SELECT p.x, e.b FROM p JOIN edge e ON e.a = p.y) s) SELECT * FROM p) r")}) {
        INFO(r);
        CHECK(how(plan(*db, "SELECT * FROM " + r + " WHERE x = 5")) != How::asked);
        for (const char* c: {"@x = 5", "@y = 5", "@x = 4"}) law(*db, "SELECT * FROM " + r + " WHERE " + c);
    }
    // A recursion that reads the row outside is that row's.
    law(*db, "SELECT q.v, (SELECT count(*) FROM (WITH RECURSIVE p(x, y) AS (SELECT a, b FROM edge WHERE w = q.v UNION SELECT p.x, e.b FROM p JOIN edge e ON e.a = p.y) SELECT * FROM p) r WHERE @x = 5) FROM q");
    law(*db, "SELECT q.v, (SELECT count(*) FROM (WITH RECURSIVE p(x, y) AS (SELECT a, b FROM edge UNION SELECT p.x, e.b FROM p JOIN edge e ON e.a = p.y AND e.w < q.v) SELECT * FROM p) r WHERE @x = 5) FROM q");
    // A text is equal to others by its collation: the row that stays of them is any.
    exec(*db, "CREATE COLLATION ci (provider = icu, locale = 'und-u-ks-level2', deterministic = false); CREATE TABLE names(a text COLLATE ci, b text COLLATE ci);"
              "INSERT INTO names VALUES ('A', 'b'), ('a', 'B'), ('B', 'c'), ('b', 'C')");
    has(*db, "SELECT * FROM (WITH RECURSIVE p(x, y) AS (SELECT a, b FROM names UNION SELECT p.x, e.b FROM p JOIN names e ON e.a = p.y) SELECT * FROM p) r WHERE x = 'a'", {"!asked"});
    // By another collation one of them is found and the others are not: that is asked of the row that stays.
    const std::string named = "(WITH RECURSIVE p(x, y) AS (SELECT a, b FROM names UNION SELECT p.x, e.b FROM p JOIN names e ON e.a = p.y) SELECT * FROM p) r";
    for (const char* c: {"@x COLLATE \"C\" = 'a'", "@x COLLATE \"C\" = 'A'", "@x = 'a'", "@y COLLATE \"C\" = 'B'"}) law(*db, "SELECT * FROM " + named + " WHERE " + c);
}

TEST_CASE("with recursive: the rows come as they are found", "[sql][recursive]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, Tables);
    // Endless ones, which end with the reader.
    const std::string steps = "(WITH RECURSIVE p(x, y) AS (SELECT id, 1 FROM emp UNION SELECT x, y + 1 FROM p) SELECT * FROM p) r";
    has(*db, "SELECT * FROM " + steps + " WHERE x = 5 LIMIT 3", {"asked by x"});
    CHECK(rows(*db, "SELECT * FROM " + steps + " WHERE x = 5 LIMIT 3") == "5,1 5,2 5,3");
    CHECK(rows(*db, "SELECT e.id, r.y FROM emp e, LATERAL (SELECT * FROM " + steps + " WHERE x = e.id LIMIT 2) r WHERE e.id < 4") == "1,1 1,2 2,1 2,2 3,1 3,2");
    CHECK(rows(*db, "SELECT count(*) FROM emp e WHERE e.id < 9 AND EXISTS (SELECT FROM " + steps + " WHERE x = e.id)") == "8");
    // One that is asked again after a reader that had enough.
    CHECK(rows(*db, "SELECT v, (SELECT string_agg(y::text, '') FROM (SELECT y FROM " + steps + " WHERE x = v % 2 + 1 LIMIT v) s) FROM generate_series(1, 5) v") == "1,1 2,12 3,123 4,1234 5,12345");
    CHECK(rows(*db, "WITH RECURSIVE p(x) AS (SELECT 1 UNION SELECT x + 1 FROM p) SELECT * FROM p WHERE x = 7 LIMIT 1") == "7");
    // The first rows are there before an error further on.
    CHECK(rows(*db, "SELECT * FROM (WITH RECURSIVE p(x, y) AS (SELECT id, 3 FROM emp UNION SELECT x, 6 / (y - 1) - 3 FROM p) SELECT * FROM p) r WHERE x = 5 LIMIT 2") == "5,3 5,0");
}

TEST_CASE("with recursive: a column that the step passes on", "[sql][recursive]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, Tables);
    has(*db, "SELECT * FROM " + Under + " WHERE x = 5", {"Recursive Union All", "Index Scan emp (id)", "Index Scan emp (boss)", "!Scan emp\n"});
    has(*db, "SELECT * FROM " + Under + " WHERE x < 5", {"Recursive Union All", "Index Scan emp (range of id)"});
    has(*db, "SELECT * FROM " + Under + " WHERE y = 5", {"Recursive Union All", "Scan emp\n", "!Index Scan emp (id)"});
    for (const char* c: {"@x = 5", "@y = 5", "@x = 5 AND @y = 15", "@x < 5", "@x BETWEEN 4 AND 6", "@x = NULL", "@x = 4 OR @y = 4", "@x = @y"}) law(*db, "SELECT * FROM " + Under + " WHERE " + c);
    law(*db, "SELECT v, (SELECT count(*) FROM " + Under + " WHERE @x = v) FROM generate_series(0, 4) v");
    law(*db, "SELECT v, r.y FROM (VALUES (5), (6), (6), (NULL)) q(v) JOIN " + Under + " ON @x = v");
    // For each row of a few others; the step's plan is the one for few rows there too.
    has(*db, "SELECT v, r.y FROM (VALUES (5), (6)) q(v) JOIN " + Under + " ON x = v", {"Lateral", "Recursive Union All", "Index Scan emp (id)", "Index Scan emp (boss)", "!Scan emp\n"});
    has(*db, "SELECT v, r.y FROM (VALUES (5), (6)) q(v) JOIN " + Under + " ON y = v", {"!Lateral", "Scan emp\n"});
    // And after a question that not all of a relation's rules can take, the plan for all rows is again one for many.
    exec(*db, "CREATE VIEW under AS SELECT * FROM " + Under);
    has(*db, "SELECT * FROM (DATALOG $$q(x, y) :- under(x, y). q(x + 1, y) :- under(x, y). r(a) :- q(5, a). r(a) :- q(6, a), q(7, a). .output r$$) t",
        {"Relation q (kept)", "Recursive Union All", "Hash Inner Join", "!Index Scan emp (boss)"});
    // Of a range there may be many rows, and the step is for many.
    has(*db, "SELECT * FROM " + Under + " WHERE x > 5", {"Index Scan emp (range of id)", "Hash Inner Join", "!Index Scan emp (boss)"});
    // A UNION ALL has every row of a class: a condition by another collation goes into the first ones, as one by the column's own does not.
    exec(*db, "CREATE COLLATION ci (provider = icu, locale = 'und-u-ks-level2', deterministic = false); CREATE TABLE names(a text COLLATE ci, b text COLLATE ci);"
              "CREATE INDEX ON names(a COLLATE \"C\"); INSERT INTO names SELECT 'n' || g, 'N' || g + 1 FROM generate_series(1, 50) g");
    const std::string named = "(WITH RECURSIVE s(x, y) AS (SELECT a, b FROM names UNION ALL SELECT s.x, e.b FROM s JOIN names e ON e.a = s.y) SELECT * FROM s) r";
    has(*db, "SELECT * FROM " + named + " WHERE x COLLATE \"C\" = 'n48'", {"Recursive Union All\n                    ->  Project (2 columns)\n                          ->  Filter"});
    for (const char* c: {"@x COLLATE \"C\" = 'n48'", "@x = 'N48'", "@x COLLATE \"C\" = 'N48'"}) law(*db, "SELECT * FROM " + named + " WHERE " + c);
    CHECK(rows(*db, "SELECT count(*) FROM " + Under + " WHERE x = 1") == rows(*db, "SELECT count(*) FROM emp WHERE id = 1 OR id BETWEEN 3 AND 5 OR id BETWEEN 9 AND 17 OR id BETWEEN 27 AND 53 OR id BETWEEN 81 AND 161 OR id BETWEEN 243 AND 485 OR id BETWEEN 729 AND 1457"));

    // Steps that pass a column on, or do not: x by another one, by a value of its own, by the padded side of an outer join, by a window.
    const std::pair<const char*, bool> steps[] = {
        {"SELECT s.x, e.id FROM emp e JOIN s ON e.boss = s.y", true},
        {"SELECT s.x, s.y + 1 FROM s WHERE s.y < 9", true},
        {"SELECT t.x, t.y * 2 FROM (SELECT x, y FROM s WHERE y BETWEEN 1 AND 500) t", true},
        {"SELECT s.x, e.id FROM s LEFT JOIN emp e ON e.boss = s.y WHERE s.y IS NOT NULL", true},
        {"SELECT s.x, e.id FROM emp e RIGHT JOIN s ON e.boss = s.y WHERE s.y IS NOT NULL", true},
        {"SELECT s.y, e.id FROM emp e JOIN s ON e.boss = s.y", false},
        {"SELECT s.x + 1, e.id FROM emp e JOIN s ON e.boss = s.y", false},
        {"SELECT e.boss, e.id FROM emp e JOIN s ON e.boss = s.y", false},
        {"SELECT x, n FROM (SELECT x, y, y * 3 + (row_number() OVER (ORDER BY x, y) - 1)::int AS n FROM s) t WHERE n BETWEEN 3 AND 300", false},
    };
    for (const auto& [step, passes]: steps) {
        const std::string q = std::format("(WITH RECURSIVE s(x, y) AS (SELECT id, id FROM emp WHERE id < 400 UNION ALL {}) SELECT * FROM s) r", step);
        INFO(q);
        CHECK(plan(*db, "SELECT * FROM " + q + " WHERE x = 5").contains("Index Scan emp (id)") == passes);
        for (const char* c: {"@x = 5", "@x = 6", "@y = 27", "@x > 390"}) law(*db, "SELECT * FROM " + q + " WHERE " + c);
    }
    // (The side of an outer join that is padded cannot read the recursion.)
    for (const char* from: {"emp e LEFT JOIN s ON e.boss = s.y", "s RIGHT JOIN emp e ON e.boss = s.y", "s FULL JOIN emp e ON e.boss = s.y"}) {
        CHECK(rows(*db, std::format("WITH RECURSIVE s(x, y) AS (SELECT id, id FROM emp UNION ALL SELECT s.x, e.id FROM {}) SELECT * FROM s WHERE x = 5", from))
              == "42P19: recursive reference to query \"s\" must not appear within an outer join");
    }
    // The same of a UNION that no question is put to.
    law(*db, "SELECT * FROM (WITH RECURSIVE s(x, y) AS (SELECT id, id FROM emp UNION SELECT s.x, e.id FROM s LEFT JOIN emp e ON e.boss = s.y) SELECT * FROM s) r WHERE @x = 5");
    has(*db, "SELECT * FROM (WITH RECURSIVE s(x, y) AS (SELECT id, id FROM emp UNION SELECT s.x, e.id FROM s LEFT JOIN emp e ON e.boss = s.y) SELECT * FROM s) r WHERE x = 5", {"Index Scan emp (id)", "Recursive Union"});
}

TEST_CASE("with recursive: random queries answer as without their conditions", "[sql][recursive][random]")
{
    const char* const given = std::getenv("MEMORIA_TEST_SEED");
    const uint64_t seed = given ? std::strtoull(given, nullptr, 10) : 1;
    INFO(seed);
    std::mt19937_64 rnd(seed);
    const auto any = [&](int n) { return int(rnd() % uint64_t(n)); };
    const auto one_of = [&](std::initializer_list<const char*> xs) { return std::string(xs.begin()[any(int(xs.size()))]); };
    int asked = 0, first = 0;
    constexpr int Stores = 6, Queries = 40;
    for (int s = 0; s < Stores; s++) {
        auto db = Database::open();
        REQUIRE(db);
        // `up`'s rows go from less to more: what follows them ends.
        exec(*db, "CREATE TABLE edge(a int, b int, w int); CREATE TABLE up(a int, b int, w int)");
        if (any(4)) exec(*db, "CREATE INDEX ON edge(a); CREATE INDEX ON up(a)");
        if (any(4)) exec(*db, "CREATE INDEX ON edge(b); CREATE INDEX ON up(b)");
        const int nodes = 4 + any(20);
        for (int i = 0, n = 5 + any(60); i < n; i++) {
            const auto node = [&] { return any(12) ? std::to_string(any(nodes)) : std::string("NULL"); };
            exec(*db, std::format("INSERT INTO edge VALUES ({}, {}, {})", node(), node(), any(4)));
            const int a = any(nodes);
            if (i < 25) exec(*db, std::format("INSERT INTO up VALUES ({}, {}, {})", a, a + 1 + any(nodes), any(4)));
        }
        for (int i = 0; i < Queries; i++) {
            const bool all = any(3) == 0;
            const std::string t = all ? "up" : "edge";
            const std::string from = one_of({"p JOIN {} e ON e.a = p.y", "{} e JOIN p ON p.y = e.a", "{} e, p WHERE e.a = p.y AND e.w > 0", "p JOIN {} e ON e.a = p.y JOIN {} f ON f.a = e.b",
                                             "(SELECT * FROM p WHERE y > 1) p JOIN {} e ON e.a = p.y", "p LEFT JOIN {} e ON e.a = p.y WHERE p.y IS NOT NULL", "p JOIN {} e ON e.a = p.y AND e.w <> p.x"});
            std::string step = "SELECT " + one_of({"p.x, e.b", "p.x, e.b", "p.x, e.b", "p.y, e.b", "e.a, e.b", "p.x, e.b + 0"}) + " FROM " + from;
            // (From the other end: it makes the row's first column less, so it ends over `up` too.)
            if (any(4) == 0) step = "SELECT e.a, p.y FROM {} e JOIN p ON p.x = e.b";
            if (!all && any(6) == 0) step = "SELECT p.y, p.x FROM p";
            for (size_t at; (at = step.find("{}")) != step.npos;) step.replace(at, 2, t);
            const std::string begin = one_of({"SELECT a, b FROM {}", "SELECT a, b FROM {} WHERE w = 1", "SELECT a, b FROM {} UNION SELECT b, b FROM {}", "SELECT a, a FROM {}", "SELECT a, max(b) FROM {} GROUP BY a"});
            std::string q = std::format("(WITH RECURSIVE p(x, y) AS ({} UNION {} {}) SELECT * FROM p) r", begin.contains("UNION") ? "(" + begin + ")" : begin, all ? "ALL" : "", step);
            for (size_t at; (at = q.find("{}")) != q.npos;) q.replace(at, 2, t);
            const std::string v = std::to_string(any(nodes)), c = one_of({"@x = ", "@x = ", "@y = ", "@x >= ", "@y < ", "@x = @y AND @x < "}) + v;
            switch (any(4)) {
                case 0: case 1: law(*db, "SELECT * FROM " + q + " WHERE " + c); break;
                case 2: law(*db, std::format("SELECT v, (SELECT count(*) FROM {} WHERE {} = v) FROM generate_series(0, 6) v", q, one_of({"@x", "@y"}))); break;
                default: law(*db, std::format("SELECT v.b, r.* FROM edge v JOIN {} ON {} = v.b WHERE v.w = 1", q, one_of({"@x", "@y"})));
            }
            const auto h = how(plan(*db, "SELECT * FROM " + q + " WHERE x = 1"));
            asked += h == How::asked;
            first += h == How::first;
        }
    }
    CHECK(asked > Stores * Queries / 4);
    CHECK(first > Stores * Queries / 8);
}
