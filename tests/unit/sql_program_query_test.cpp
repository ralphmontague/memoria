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

// Programs without recursion as queries (docs/query-core-design.md, 8). The laws:
//  - Q1: a program gives the rows that the engine of programs gives;
//  - Q2: a rule that is a join has the plan of the query that is this join.

#include "../../dsl-engine/sql/lib/analyze/analyze.hpp"
#include "../../dsl-engine/sql/lib/exec/recursion.hpp"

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

std::string rows(Statement& st, char between = ' ')
{
    std::string r;
    while (true) {
        auto more = st.step();
        if (!more) return std::string(sqlstate(more.error())) + ": " + sql_message(more.error());
        if (!*more) return r;
        if (!r.empty()) r += between;
        for (int c = 0; c < int(st.column_count()); c++) r += (c ? "," : "") + format(st.column(c)).value_or("NULL");
    }
}

std::string rows(Database& db, const std::string& text, char between = ' ')
{
    auto st = db.prepare(text);
    if (!st) return std::string(sqlstate(st.error())) + ": " + sql_message(st.error());
    return rows(*st, between);
}

// While it lives programs run in the engine of their own.
struct ByEngine {
    ByEngine() { Binder::programs_by_engine = true; }
    ~ByEngine() { Binder::programs_by_engine = false; }
};

std::string plan(Database& db, const std::string& q) { return rows(db, "EXPLAIN " + q, '\n'); }

bool a_query(Database& db, const std::string& q)
{
    const std::string p = plan(db, q);
    if (p.starts_with("42") || p.starts_with("XX")) FAIL_CHECK(q + ": " + p);
    return !p.contains("Datalog Program");
}

// Q1 of a statement whose FROM has programs: its rows in both ways. Whether a query came of it.
bool same(Database& db, const std::string& q)
{
    const std::string now = rows(db, q);
    std::string then;
    {
        ByEngine e;
        then = rows(db, q + " -- by the engine");
    }
    INFO(q);
    INFO(plan(db, q));
    CHECK(now == then);
    return a_query(db, q);
}

// The plans of a recursion's rules for one of its relations, in an EXPLAIN.
std::string rules_for(const std::string& plan, const std::string& rel)
{
    std::string r;
    size_t in = std::string::npos;          // the indent of the rule that is being read
    for (size_t at = 0; at < plan.size();) {
        const size_t end = std::min(plan.find('\n', at), plan.size());
        const std::string line = plan.substr(at, end - at);
        const size_t indent = line.find_first_not_of(' ');
        if (in != std::string::npos && indent <= in) in = std::string::npos;
        if (line.ends_with("->  " + rel) || line.ends_with("->  " + rel + ", first rows")) in = indent;
        else if (in != std::string::npos) r += line + "\n";
        at = end + 1;
    }
    return r;
}

std::string of(const std::string& program, const std::string& rest = "") { return "SELECT * FROM (DATALOG $$" + program + "$$) p " + rest; }

}

TEST_CASE("program query: a rule is the join that it says", "[sql][program-query]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(a int PRIMARY KEY, b int NOT NULL, c text)");
    exec(*db, "CREATE TABLE u(a int PRIMARY KEY)");
    exec(*db, "CREATE TABLE o(id bigint PRIMARY KEY, who int, total int)");
    exec(*db, "CREATE INDEX ON o(who)");
    exec(*db, "INSERT INTO t SELECT g, g % 7, 'c' || g FROM generate_series(1, 2000) g");
    exec(*db, "INSERT INTO u VALUES (5), (77)");
    exec(*db, "INSERT INTO o SELECT g, CASE WHEN g % 11 = 0 THEN NULL ELSE g % 500 END, g % 3 FROM generate_series(1, 3000) g");

    exec(*db, "CREATE TABLE day(i int PRIMARY KEY, w int NOT NULL, d date NOT NULL)");
    exec(*db, "CREATE INDEX ON day(d)");
    exec(*db, "INSERT INTO day SELECT g, g % 7, date '2026-01-01' + g FROM generate_series(1, 300) g");

    // Q2. What follows from a key is not made distinct.
    const auto as = [&](const std::string& program, const std::string& query, const std::string& rest = "") {
        INFO(program);
        CHECK(plan(*db, of(program, rest)) == plan(*db, "SELECT * FROM (SELECT * FROM (" + query + ") q) p " + rest));
        CHECK(rows(*db, of(program, rest + " ORDER BY 1, 2")) == rows(*db, "SELECT * FROM (" + query + ") p " + rest + " ORDER BY 1, 2"));
    };
    as("r(a, b) :- u(a), t(a: a, b: b).", "SELECT u.a::bigint AS a, t.b::bigint AS b FROM u, t WHERE t.a = u.a");
    as("r(a, b) :- t(a: a, b: b).", "SELECT a::bigint AS a, b::bigint AS b FROM t", "WHERE a = 7");
    as("r(a, b) :- t(a: a, b: b).", "SELECT a::bigint AS a, b::bigint AS b FROM t", "WHERE a < 7");
    as("r(a, b) :- t(a: a, b: b), b = 3, a > 1990.", "SELECT a::bigint AS a, b::bigint AS b FROM t WHERE b = 3 AND a > 1990");
    as("r(i, c) :- u(x), o(id: i, who: x), t(a: x, c: c).", "SELECT o.id AS i, t.c FROM u, o, t WHERE o.who IS NOT NULL AND t.c IS NOT NULL AND o.who = u.a AND t.a = u.a");
    as("r(a, b) :- t(a: a, b: b), !u(a).", "SELECT a::bigint AS a, b::bigint AS b FROM t WHERE NOT EXISTS (SELECT 1 FROM u WHERE u.a = t.a)");
    as("r(a, b) :- t(a: a, b: b), 1990 < a, 3 = b.", "SELECT a::bigint AS a, b::bigint AS b FROM t WHERE 1990 < a AND 3 = b");
    as("r(i, w) :- day(i: i, w: w, d: \"2026-03-01\").", "SELECT i::bigint AS i, w::bigint AS w FROM day WHERE d = DATE '2026-03-01'");
    as("r(b, w) :- t(b: b, c: w).", "SELECT DISTINCT b::bigint AS b, c AS w FROM t WHERE c IS NOT NULL", "WHERE b = 2");

    const auto has = [&](const std::string& q, std::initializer_list<std::string_view> parts) {
        const std::string p = plan(*db, q);
        INFO(q + "\n" + p);
        for (const auto x: parts) CHECK((x.starts_with('!') ? !p.contains(x.substr(1)) : p.contains(x)));
    };
    has(of("r(a, b) :- u(a), t(a: a, b: b)."), {"Index Scan t (a)", "!Distinct", "!Program"});
    has(of("r(b) :- t(b: b)."), {"Distinct"});
    // Keys: one that may be NULL too, one of several columns, none of some of the rows or of a part of its columns.
    exec(*db, "CREATE TABLE y(a int UNIQUE, b int NOT NULL, c int NOT NULL, d int NOT NULL, UNIQUE (b, c))");
    exec(*db, "CREATE UNIQUE INDEX ON y(d) WHERE c > 0");
    exec(*db, "INSERT INTO y VALUES (NULL, 1, 1, 1), (NULL, 1, 2, 2), (3, 2, 1, 3), (4, 2, 0, 3)");
    has(of("r(x) :- y(a: x)."), {"!Distinct"});
    has(of("r(x, z) :- y(b: x, c: z)."), {"!Distinct"});
    has(of("r(x) :- y(b: x)."), {"Distinct"});
    has(of("r(x) :- y(d: x)."), {"Distinct"});
    has(of("r(x) :- y(b: x, c: _)."), {"Distinct"});
    has(of("r(x) :- y(b: x, c: 1)."), {"!Distinct"});
    has(of("r(x, z) :- y(b: x, c: y), z = y."), {"!Distinct"});
    has(of("r(x + 1) :- t(a: x)."), {"Distinct", "!Filter"});
    // A quotient by a constant is there for every number, but by 0, and by -1 of the least one.
    for (const char* q: {"r(x / 2) :- t(a: x).", "r(x % 2) :- t(a: x).", "r(x / -2) :- t(a: x)."}) has(of(q), {"Distinct", "!Filter"});
    for (const char* q: {"r(bits(x, 3)) :- t(a: x).", "r(x / 0) :- t(a: x).", "r(x % -1) :- t(a: x).", "r(2 / x) :- t(a: x)."}) has(of(q), {"Distinct", "Filter"});
    exec(*db, "CREATE TABLE parts(a int NOT NULL) PARTITION BY LIST (a); CREATE TABLE parts1 PARTITION OF parts FOR VALUES IN (1)");
    exec(*db, "CREATE UNIQUE INDEX ON ONLY parts(a)");           // not there yet in the partition
    exec(*db, "INSERT INTO parts VALUES (1), (1)");
    exec(*db, "CREATE TABLE lists(a int NOT NULL) PARTITION BY LIST (a); CREATE TABLE lists1 PARTITION OF lists FOR VALUES IN (1)");
    exec(*db, "ALTER TABLE ONLY lists ADD UNIQUE (a)");
    exec(*db, "INSERT INTO lists VALUES (1), (1)");
    exec(*db, "CREATE TABLE ranges(a int NOT NULL, b int NOT NULL) PARTITION BY LIST (a); CREATE TABLE ranges1 PARTITION OF ranges FOR VALUES IN (1)");
    exec(*db, "CREATE UNIQUE INDEX ON ranges(a, b)");
    has(of("r(x) :- lists(a: x)."), {"Distinct"});
    has(of("r(x, y) :- ranges(a: x, b: y)."), {"!Distinct"});
    has(of("r(x) :- parts(a: x)."), {"Distinct"});
    exec(*db, "CREATE VIEW some_t AS SELECT b AS m, a AS k FROM t WHERE b < 5");
    exec(*db, "CREATE VIEW pairs AS SELECT u.a AS k, t.a AS m FROM u, t");
    has(of("r(x) :- some_t(k: x)."), {"!Distinct"});
    has(of("r(x) :- some_t(m: x)."), {"Distinct"});
    has(of("r(x) :- pairs(k: x)."), {"Distinct"});
    has(of("r(x) :- parts(a: x). r(x) :- pairs(k: x). r(x) :- some_t(m: x)."), {"Distinct"});
    // The tables of a rule that is made distinct are so only where it makes fewer rows.
    const auto distincts = [&](const std::string& q) {
        const std::string p = plan(*db, q);
        int n = 0;
        for (size_t at = 0; (at = p.find("Distinct", at)) != p.npos; at++) n++;
        return n;
    };
    CHECK(distincts(of("r(x, y) :- t(b: x), t(b: y).")) == 3);
    CHECK(distincts(of("r(x) :- t(b: x), x > 2.")) == 1);
    // A variable that is a constant is none of the frame's.
    has(of("r(a, n) :- u(a), x = 5, n = count : { t(a: _, b: x) }."), {"!Lateral"});
    has(of("r(a, n) :- u(a), n = count : { t(a: _, b: a) }."), {"Lateral", "!Hash Left Join"});
    has(of("r(a, n) :- t(a: a), n = count : { t(a: _, b: a) }."), {"!Lateral", "Hash Left Join", "Aggregate (1 keys"});
    has(of("r(a, n) :- u(a), n = count : { t(a: _, b: b), b < a }."), {"Lateral"});
    for (const char* q: {"r(x) :- parts(a: x).", "r(x) :- lists(a: x).", "r(x) :- some_t(m: x).", "r(x) :- pairs(k: x).", "r(x) :- y(a: x).", "r(x, z) :- y(b: x, c: z).", "r(x) :- y(b: x).", "r(x) :- y(d: x).", "r(x) :- y(b: x, c: 1).", "r(x) :- y(a: null, b: x)."}) {
        CHECK(same(*db, of(q, "ORDER BY p")));
    }
    // Equal rows of a table that are many for one of the other atoms' are made one before they multiply.
    has(of("r(x, y) :- t(b: x), t(b: y), x != y."), {"Distinct"});
    CHECK(rows(*db, "SELECT count(*) FROM (" + of("r(x, y) :- t(b: x), t(b: y), x != y.") + ") c") == "42");
    // A condition from outside goes through relations to the tables.
    const std::string two = "late(w, n) :- spent(w, n), n > 3. spent(w, n) :- t(a: w), n = sum x, i : { o(id: i, who: w, total: x) }.";
    const std::string chain = "far(a, c) :- near(a, b), t(a: b, c: c). near(x, b) :- t(a: x, b: b).";
    has(of(chain, "WHERE a = 5"), {"Index Scan t (a)", "!Scan t\n"});
    CHECK(rows(*db, of(chain, "WHERE a = 5")) == "5,c5");
    CHECK(same(*db, of(chain, "WHERE a = 5")));
    CHECK(same(*db, of(chain, "ORDER BY 1, 2")));

    // Relations that the output does not rest on are nobody's concern.
    has(of(".output r r(a) :- u(a). more(a) :- u(a). more(a) :- more(b), t(a: a, b: b)."), {"!Program"});
    has(of(".output r r(a) :- q(a), p(a). q(a) :- u(a). p(a) :- t(a: a). more(a) :- q(a), p(a)."), {"!Program"});
    // A nest of relations as deep as a program may have.
    const auto nest = [](int n) {
        std::string s = "r(a) :- r0(a). ";
        for (int i = 0; i < n; i++) s += std::format("r{}(a) :- r{}(a). ", i, i + 1);
        return s + std::format("r{}(a) :- u(a).", n);
    };
    has(of(nest(40)), {"!Program"});
    CHECK(same(*db, of(nest(40), "ORDER BY a")));
    CHECK_FALSE(same(*db, of(nest(2000), "ORDER BY a")));

    // What counts in the order of the run, and what has a term for a column.
    has(of("r(a, b) :- t(a: a, b: b). r(a, c) :- r(a, b), t(a: b, b: c)."), {"Recursion (r)", "!Datalog Program"});
    has(of(".decl r(a: number, b: number) choice-domain b .output r r(a, b) :- t(a: a, b: b)."), {"Rows once (r by choice)", "!Datalog Program"});
    // A rule that counts, wherever in it that is.
    for (const char* q: {"r(a, autoinc()) :- u(a).", "r(a, autoinc() + 1) :- u(a).", "r(a, i) :- u(a), i = autoinc().", "r(a) :- u(a), t(a: autoinc()).",
                         "r(n) :- n = count : { t(a: autoinc()) }.", "r(n) :- n = sum x : { u(_), x = autoinc() }."}) {
        has(of(q), {"Relation r (computed once)", "Rows once (r)", "!Datalog Program"});
    }
    has(of("r(ord(c)) :- t(c: c)."), {"Distinct", "!Datalog Program"});
}

TEST_CASE("program query: Q1, one of each", "[sql][program-query]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE n(i int PRIMARY KEY, s smallint NOT NULL, b bigint, r real NOT NULL, f double precision NOT NULL, x text COLLATE \"C\", v varchar(20) NOT NULL)");
    exec(*db, "INSERT INTO n VALUES (1, 10, 100, 0.5, 1.5, 'b', 'one'), (2, 20, NULL, '-0', '-0', 'B', 'two'), (3, -5, 9223372036854775807, 'NaN', 'NaN', NULL, 'one'), "
              "(4, 10, -9223372036854775808, 'Infinity', '-Infinity', '', ''), (5, 0, 0, 0, 0, 'a''b', 'b')");
    exec(*db, "CREATE TABLE d(i int NOT NULL, d date NOT NULL, tm time NOT NULL, ts timestamp NOT NULL, tz timestamptz NOT NULL, yes boolean NOT NULL, m numeric NOT NULL, u uuid NOT NULL)");
    exec(*db, "INSERT INTO d VALUES (1, '2026-01-31', '10:00', '2026-01-31 10:00', '2026-01-31 10:00+00', true, 1.50, 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'), "
              "(1, '2026-01-31', '10:00', '2026-01-31 10:00', '2026-01-31 10:00+00', true, 1.5, 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'), "
              "(2, '2026-02-01', '10:00:01.5', '2026-02-01', '2026-02-01 10:00+00', false, 100, 'b0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'), "
              "(3, '-infinity', '24:00', 'infinity', '-infinity', true, 0.00, '00000000-0000-0000-0000-000000000000')");
    exec(*db, "CREATE TABLE e(a int NOT NULL, b int NOT NULL, w int NOT NULL)");       // equal rows
    exec(*db, "INSERT INTO e SELECT g % 5, g % 7, g % 3 FROM generate_series(0, 200) g");
    exec(*db, "CREATE INDEX ON e(a)");
    exec(*db, "CREATE COLLATION ci (provider = icu, locale = 'und-u-ks-level2', deterministic = false)");
    exec(*db, "CREATE TABLE k(x text COLLATE ci NOT NULL, y text COLLATE \"en-US-x-icu\" NOT NULL)");
    exec(*db, "INSERT INTO k VALUES ('a', 'b'), ('A', 'B'), ('b', 'a'), ('B', 'Z'), ('a', 'b')");

    const auto query = [&](const std::string& program, const std::string& rest = "") {
        INFO(program);
        CHECK(same(*db, of(program, rest + " ORDER BY p")));
    };
    // Atoms: equal variables, constants, expressions, `_`, every type.
    query("r(i, s, b, rr, f, x, v) :- n(i, s, b, rr, f, x, v).");
    query("r(i, f, r) :- n(i: i, f: f, r: r).");
    query("r(i, r * 2.0) :- n(i: i, r: r).");
    // A value that is compared is there; one beside it is not for that, nor for a comparison of what it is made of.
    query("r(i, y) :- n(i: i, s: s), y = 100 / s, y > 4.");
    query("r(i, y) :- n(i: i, s: s), y = 100 / s, s < 15.");
    query("r(i, y, z) :- n(i: i, s: s, b: b), y = 100 / s, z = 7 / b, y != 10.");
    query("r(i, s / -1, s % 3) :- n(i: i, s: s).");
    // The condition of a view that there is no value is its own.
    exec(*db, "CREATE VIEW without_b AS SELECT i, b FROM n WHERE b IS NULL");
    query("r(i) :- without_b(i: i, b: x), x < 5.");
    CHECK(rows(*db, of("r(i) :- without_b(i: i, b: x), x < 5.")) == "");
    const auto asked_for_value = [&](const std::string& program) {
        struct Seen {
            Seen() { Binder::check_l4 = true; }
            ~Seen()
            {
                Binder::plan_seen = nullptr;
                Binder::check_l4 = false;
            }
        } seen;
        int n = 0;
        const auto in_expr = [&](this const auto& self, const BExpr& e) -> void {
            n += e.kind == BK::is_null && e.negated;
            for (const auto& x: e.args) self(*x);
        };
        const auto in_plan = [&](this const auto& self, const Plan& p) -> void {
            if (p.pred) in_expr(*p.pred);
            if (p.in) self(*p.in);
            if (p.in2) self(*p.in2);
            for (const auto& x: p.inputs) self(*x);
        };
        Binder::plan_seen = [&](const Plan& p) { in_plan(p); };
        rows(*db, of(program));
        return n;
    };
    CHECK(asked_for_value("r(i, y) :- n(i: i, s: s), y = 100 / s.") == 1);
    CHECK(asked_for_value("r(i, y) :- n(i: i, s: s), y = 100 / s, y > 4.") == 0);
    CHECK(asked_for_value("r(i, y) :- n(i: i, s: s), y = 100 / s, s < 15.") == 1);
    CHECK(asked_for_value("r(i, y) :- n(i: i, s: s), y = 100 / s, y + 1 > 4.") == 1);
    query("r(i, b) :- n(i: i, b: null), b = 1.");
    query("r(i) :- n(i: i, s: 3000000000).");
    query("r(i) :- n(i: i, s: -40000).");
    query("r(v) :- n(i: 4294967298, v: v).");       // 2 in its lower half, which is an int's
    query("r(i) :- n(i: i, s: s), 3000000000 > s, -3000000000 < i.");
    query("r(a) :- e(a, a, _).");
    query("r(a, w) :- e(a, 3, w).");
    query("r(a, w) :- e(a, a + 1, w).");
    query("r(i, j) :- n(i: i, s: s), n(i: j, s: s).");
    query("r(i, j) :- n(i: i, f: f), n(i: j, r: f).");
    query("r(i, j) :- n(i: i, x: x), n(i: j, v: x).");
    query("r(i, j) :- n(i: i, b: b), n(i: j, s: b).");
    query("r(i) :- n(i: i, x: \"B\").");
    query("r(i) :- n(i: i, r: 0.5).");
    query("r(i) :- n(i: i, s: 100000).");
    query("r(x, y) :- k(x, y).");
    query("r(x) :- k(x, _).");
    query("r(y, z) :- k(x, y), k(x, z).");
    query("r(x, y) :- k(x, _), k(_, y), x < y.");
    query("r(n) :- n = count : { k(_, _) }.");
    query("r(x) :- x = max y : { k(_, y) }.");
    query("r(i, d, tm, ts, tz, y, m, u) :- d(i, d, tm, ts, tz, y, m, u).");
    query("r(i, j) :- d(i, d, _, _, _, _, _, _), d(j, e, _, _, _, _, _, _), d < e.");
    query("r(i, j) :- d(i, _, _, _, _, _, m, _), d(j, _, _, _, _, _, m, _).");
    query("r(i, e) :- d(i, d, _, _, _, _, _, _), e = d + 1, d(_, e, _, _, _, _, _, _).");
    query("r(i, z + 1000000) :- d(i, _, _, _, z, _, _, _), z > \"2026-01-01 00:00:00+00\".");
    query("r(d, e - d) :- d(1, d, _, _, _, _, _, _), d(2, e, _, _, _, _, _, _).");
    query("r(i) :- d(i, d, _, _, _, _, _, _), \"2026-02-01\" > d.");
    query("r(y) :- d(_, _, _, _, _, y, _, _), y != \"false\".");
    query("r(x, m) :- x = max a : { d(_, a, _, _, _, _, _, _) }, m = min b : { d(_, _, b, _, _, _, _, _) }.");
    query(".decl r(w: number, m: numeric) .output r r(w, m) :- w = pick x by 3 : { d(x, _, _, _, _, _, m, _) }.");
    query(".decl r(w: number, y: boolean, u: uuid) .output r r(w, y, u) :- w = pick 1 by 7 : { d(_, _, _, _, _, y, _, u) }.");
    query(".decl r(d: date, y: boolean, m: numeric) .output r r(\"2026-05-01\", \"true\", \"1.50\"). r(d, y, m) :- d(_, d, _, _, _, y, m, _).");
    // Constraints and functors, those without a value too.
    query("r(i) :- n(i: i, f: f), f < 1.0.");
    query("r(i) :- n(i: i, f: f), f >= 0.0.");
    query("r(i, j) :- n(i: i, f: f), n(i: j, f: g), f = g.");
    query("r(i, x) :- n(i: i, s: s), x = 100 / s.");
    query("r(i, 7 % s) :- n(i: i, s: s).");
    query("r(i, b + 1) :- n(i: i, b: b).");
    query("r(i, b * 2 - i) :- n(i: i, b: b).");
    query("r(i, -f, 1.0 / f) :- n(i: i, f: f).");
    query("r(i, to_string(f), to_string(i)) :- n(i: i, f: f).");
    query("r(i, to_number(x)) :- n(i: i, x: x).");
    query("r(i, to_number(\"12\")) :- n(i: i).");
    query("r(cat(x, \"-\", v), strlen(x), substr(v, 1, 2)) :- n(x: x, v: v).");
    query("r(v) :- n(v: v), match(\"(o|t).*\", v).");
    query("r(v) :- n(v: v), !match(\"o.*\", v), contains(\"w\", v).");
    query("r(v) :- n(v: v), match(\"(\", v).");
    query("r(v) :- n(v: v), !match(\"o.*\", v).");
    query("r(v) :- n(v: v), !contains(\"w\", v).");
    query("r(min(i, s, 7), max(x, v)) :- n(i: i, s: s, x: x, v: v).");
    query("r(i band 1, i bxor s, i bshl 2, i land s) :- n(i: i, s: s).");
    query("r(to_number(to_unsigned(i)), to_number(to_unsigned(i) + 1u)) :- n(i: i).");
    query(".decl big(u: unsigned) .decl r(u: symbol) .output r big(18446744073709551615). big(to_unsigned(i)) :- n(i: i). r(to_string(u)) :- big(u), u > 3.");
    query("r(i, lot(5, i, v, f)) :- n(i: i, v: v, f: f).");
    query("r(i, bits(i, 16)) :- n(i: i).");
    query("r(i, y) :- n(i: i, s: s), y = i + s + i * s - s * 3 + i * i, y > 0.");
    query("r(z) :- n(i: i), a = i + i, b = a + a, c = b + b, d = c + c, e = d + d, f = e + e, z = f + f.");
    query("r(z) :- n(i: i, s: s), a = i * 1 + 2 + 3 + 4 + 5 + 100 / s, z = a + 1.");
    std::string doubled = "r(z) :- n(i: a0)";
    for (int i = 0; i < 40; i++) doubled += std::format(", a{} = a{} + a{}", i + 1, i, i);
    query(doubled + ", z = a40.");
    query(".table k(x) .decl r(n: number) .output r r(n) :- n = count : { k(_) }.");
    query("r(1). r(2). r(2). r(1 + 2). r(x) :- x = 5.");
    query("r(x) :- x = 5, x < 4.");
    query("r(\"a\", 1.5). r(\"b\", -0.0). r(\"b\", 0.0).");
    // Negations.
    query("r(i) :- n(i: i), !e(i, _, _).");
    query("r(i, j) :- n(i: i), n(i: j), !e(i, j, _).");
    query("r(i) :- n(i: i, s: s), !e(i, s / 10, 1).");
    query("r(i) :- n(i: i, s: s), !e(i, 10 / s, 1).");
    query("r(a) :- e(a, _, _), !q(a). q(b) :- e(_, b, _), b < 3.");
    query("r(a) :- e(a, _, _), !e(a, a, _).");
    query("r(1) :- !n(i: 9).");
    query("r(1) :- !n(i: 1).");
    query("r(x, y) :- d(_, _, _, _, _, x, _, y), !d(3, _, _, _, _, x, _, y).");
    // Aggregates: of none, of equal rows, with what is outside, one in another, with witnesses, in heads and in conditions.
    query("r(a, n) :- e(a, _, _), n = count : { e(a, _, _) }.");
    query("r(n, s, m) :- n = count : { e(_, _, _) }, s = sum w : { e(_, _, w) }, m = mean w : { e(_, _, w) }.");
    query("r(i, n, s) :- n(i: i), n = count : { e(i, i, _) }, s = sum b : { e(i, b, _), b > i }.");
    query("r(i, m) :- n(i: i), m = min b : { e(i, b, _), b > 3 }.");
    query("r(i, m) :- n(i: i), m = mean b : { e(i, b, _), b > 5 }.");
    query(".decl r(i: number, m: number, w: number) .output r r(i, m, w) :- n(i: i), m = max b : { e(i, b, w) }.");
    query(".decl r(i: number, w: number) .output r r(i, w) :- n(i: i), _ = max b : { e(i, b, w) }.");
    query("r(s) :- s = sum f : { n(f: f) }.");
    query("r(s) :- s = sum f : { n(i: i, f: f), i != 3, i != 4 }.");
    query("r(y) :- y = max z + y : { e(a, z, _), e(b, y, _), a != b }.");          // the result's name is one within too
    query("r(i) :- n(i: i), count : { e(i, _, _) } > 15.");
    query("r(i, c) :- n(i: i), c = count : { e(i, _, _) }.");
    query("r(i, n) :- n(i: i), n = count : { e(a, _, _), a < i, a > count : { n(s: a) } }.");
    query("r(i, n) :- n(i: i), n = sum m : { e(i, b, _), m = count : { e(b, i, _) } }.");
    query("r(i, n) :- n(i: i), n = count : { e(a, _, _), m = count : { n(s: a) }, m = i }.");
    query("r(n) :- n = count : { q(_) }. q(a + b) :- e(a, b, _).");
    query("r(n) :- n = count : { e(a, _, _), e(_, a, _) }.");
    query("r(i, n) :- n(i: i), n = count : { !e(i, 1, 1), n(i: j), j > i }.");
    query("r(m) :- m = max x : { n(x: x) }.");
    query(".decl r(i: number, b: number, v: number) .output r r(i, b, v) :- n(i: i), v = pick w by i : { e(i, b, w) }.");
    // Ranges.
    query("r(x) :- x = range(1, 5).");
    query("r(i, x) :- n(i: i), x = range(i, 4).");
    query("r(i, x) :- n(i: i), x = range(0, 10, i).");
    query("r(x) :- x = range(0.0, 1.0, 0.25).");
    query("r(x) :- x = range(1, 5), x = range(3, 8).");
    query("r(x) :- n(i: x), x = range(2, 4).");
    query("r(i) :- n(i: i), i + 1 = range(2, 4).");
    query("r(i, j) :- n(i: i), e(j, _, _), i = range(j, 7, 2).");
    query("r(i, x) :- n(i: i), x = range(0, i).", "WHERE x = 2");
    query("r(i, n) :- n(i: i), n = sum x : { x = range(1, i), x < 4 }.");
    query("r(x) :- n(s: s), x = range(0, 10 / s).");
    // Several rules, relations through relations, without columns or rows.
    query("r(x) :- a(x). r(x) :- b(x). a(x) :- e(x, _, _), x < 3. b(x) :- e(_, x, _), x > 2. b(9).");
    query("r(x) :- a(x). r(x) :- b(x). r(x) :- n(i: x). a(x) :- n(i: x). b(x) :- n(i: x), x != 3.");
    query("r(x) :- n(i: x), yes(). yes().");
    query("r(x) :- n(i: x), !yes(). yes() :- n(i: 7).");
    query("r(x, y) :- a(x), b(y). a(x) :- e(x, _, 1). b(y) :- e(_, y, 2), y != 3.");
    query(".type P = [a: number, v: symbol] .decl q(p: P) .decl r(a: number, v: symbol) .output r q([i, v]) :- n(i: i, v: v). r(a, v) :- q([a, v]), match(\"o.*\", v), q([_, w]), match(\"t.*\", w).");
    query(".type P = [a: number, v: symbol] .decl q(p: P) .decl r(a: number, v: symbol) .output r q([i, v]) :- n(i: i, v: v), match(\"(o|t).*\", v). r(a, v) :- q([a, v]).");
    query(".decl q(x: number) .decl r(x: number) .output r r(x) :- q(x). r(x) :- n(i: x), !q(x).");
    query(".table e(a, b, w) .decl r(a: number, b: number) .output r r(a, b) :- e(a, b, _). e(7, 7, 7).");
    query(".table e(a, b) .decl r(a: number, n: number) .output r r(a, n) :- e(a, _), n = count : { e(a, _) }. e(3, 300). e(a, 400) :- n(i: a).");
    std::string many;
    for (int i = 0; i < 300; i++) many += std::format("r({}, \"{}\"). r(x + {}, v) :- n(i: x, v: v), x < 3. ", i % 200, i, i);
    query(many);
}

// The circuit takes a program's rules, not the query that is made of them elsewhere.
TEST_CASE("program query: incremental SQL views over programs", "[sql][program-query]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(a int PRIMARY KEY, b int NOT NULL, c text NOT NULL)");
    exec(*db, "INSERT INTO t SELECT g, g % 4, 'c' || g FROM generate_series(1, 9) g");
    exec(*db, "CREATE VIEW sums AS DATALOG $$r(b, n, m) :- t(b: b), n = sum a * 2 : { t(a: a, b: b) }, m = max c : { t(a: _, b: b, c: c) }.$$");
    const std::vector<std::string> queries{
        "SELECT b, n, m FROM sums WHERE n > 12",
        "SELECT b, count(*) AS n FROM (DATALOG $$r(a, b) :- t(a: a, b: b), !t(a: b, b: _), match(\"c.*\", \"c1\").$$) p GROUP BY b",
        "SELECT a, x FROM (DATALOG $$r(a, x) :- t(a: a, b: b), x = range(0, b).$$) p WHERE x < 3",
        "SELECT b, x, w FROM (DATALOG $$.decl r(b: number, x: number, w: float) .output r r(b, x, w) :- t(b: b), _ = pick 1 by b : { t(a: x, b: b) }, w = mean a : { t(a: a, b: b), a != 3 }.$$) p WHERE x > 0",
        "SELECT a, n FROM (DATALOG $$r(a, n) :- t(a: a), n = count : { t(a: b), b < a }. r(0, 7).$$) p WHERE n % 2 = 1",
    };
    for (size_t i = 0; i < queries.size(); i++) exec(*db, std::format("CREATE MATERIALIZED VIEW v{} WITH (incremental = true) AS {}", i, queries[i]));
    const auto kept = [&] {
        for (size_t i = 0; i < queries.size(); i++) {
            INFO(queries[i]);
            const std::string now = rows(*db, queries[i] + " ORDER BY 1");
            CHECK(now != "");
            CHECK(rows(*db, std::format("SELECT * FROM v{} ORDER BY 1", i)) == now);
        }
    };
    kept();
    exec(*db, "INSERT INTO t VALUES (20, 1, 'x')");
    exec(*db, "DELETE FROM t WHERE a = 2");
    kept();
    exec(*db, "UPDATE t SET b = b + 1, c = 'd' || c");
    kept();
}

// A relation that several rules read is computed once, or for each reader that an index finds the rows of; the rows that a rule
// reads in a frame are kept over its runs, and found by their values.
TEST_CASE("program query: relations read more than once", "[sql][program-query]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(a int PRIMARY KEY, b int NOT NULL, c text)");
    exec(*db, "CREATE TABLE e(a int NOT NULL, b int NOT NULL)");
    exec(*db, "INSERT INTO t SELECT g, g % 50, CASE WHEN g % 9 = 0 THEN NULL ELSE 'c' || g % 30 END FROM generate_series(1, 400) g");
    exec(*db, "INSERT INTO e SELECT g % 300, g * 7 % 401 FROM generate_series(1, 900) g");
    const auto count = [](const std::string& p, std::string_view what) {
        int n = 0;
        for (size_t at = 0; (at = p.find(what, at)) != p.npos; at++) n++;
        return n;
    };
    struct Parts {
        std::string_view what;
        int n;
    };
    const auto query = [&](const std::string& program, std::initializer_list<Parts> parts, const std::string& rest = "") {
        const std::string q = of(program, rest + " ORDER BY p");
        const std::string p = plan(*db, q);
        INFO(q + "\n" + p);
        CHECK(same(*db, q));
        for (const auto& x: parts) {
            INFO(x.what);
            CHECK(count(p, x.what) == x.n);
        }
    };
    const std::string two = "q(x, y) :- e(a: x, b: z), e(a: z, b: y). ";
    query(two + "r(x, y) :- q(x, y), x < y. r(x, y) :- q(y, x), x > 200.", {{"Relation q (kept)", 2}, {"as above", 1}, {"Scan e", 2}});
    query(two + "r(x, y) :- q(x, z), q(z, y).", {{"Relation q (kept)", 2}, {"Scan e", 2}});
    query(two + "r(x, x) :- q(x, _). r(x, y) :- q(x, y), !q(y, x).", {{"Relation q (kept)", 2}});
    query(two + "r(a, n) :- t(a: a), q(a, _), n = count : { q(a, _) }.", {{"Relation q (kept)", 2}});
    query(two + "r(a, n) :- t(a: a), n = count : { q(a, x), q(x, _) }.", {{"Relation q (kept)", 2}});
    // By the key of a table each reader has its rows from there.
    const std::string view = "q(a, b) :- t(a: a, b: b). ";
    exec(*db, "CREATE TABLE big(a int PRIMARY KEY, b int NOT NULL)");
    exec(*db, "INSERT INTO big SELECT g, g % 50 FROM generate_series(1, 12000) g");
    query("q(a, b) :- big(a: a, b: b). r(x, y) :- q(5, x), q(x, y).", {{"Index Scan big (a)", 2}, {"kept", 0}});
    query(view + "r(x, y) :- q(x, z), q(z, y).", {{"Index Scan t (a)", 1}, {"kept", 0}}, "WHERE x = 7");
    query("q(a, b) :- big(a: a, b: b). r(x, y) :- q(5, x), q(y, x).", {{"Index Scan big (a)", 1}, {"kept", 0}, {"Relation q", 1}});      // no index by b
    query(view + "r(x, y) :- q(x, y). r(x, y) :- q(y, x).", {{"Index Scan t (a)", 1}, {"Relation q", 1}, {"kept", 0}}, "WHERE x = 7");
    exec(*db, "CREATE TABLE long(a bigint PRIMARY KEY, b bigint NOT NULL)");
    exec(*db, "INSERT INTO long SELECT a, b FROM t");
    query(view + "r(x, y, z) :- long(a: x, b: z), q(z, y), !q(y + 1, z).", {{"Index Scan long (range of a)", 1}, {"Relation q", 1}, {"kept", 0}}, "WHERE x < 7");
    // A reader in an aggregate that is found by the rows beside it, and is asked for a value from outside too: one frame in another.
    exec(*db, "CREATE TABLE few(i int PRIMARY KEY)");
    exec(*db, "INSERT INTO few VALUES (3), (7), (8), (53), (57), (103)");
    query(view + "r(x, n) :- few(i: x), n = count : { few(i: y), q(y, x) }. r(a, 1000) :- q(a, _).", {{"Lateral (per row)", 2}, {"Index Scan t (a)", 1}, {"Relation q", 1}});
    CHECK(rows(*db, of(view + "r(x, n) :- few(i: x), n = count : { few(i: y), q(y, x) }. r(a, 1000) :- q(a, _).", "WHERE n < 1000 ORDER BY p")) == "3,3 7,2 8,1 53,0 57,0 103,0");
    // Sixteen readers by what they ask for; those after them read the rows kept.
    std::string many = view;
    for (int i = 1; i <= 20; i++) many += std::format("r({}, x) :- q({}, x). ", i, i);
    query(many, {{"Index Scan t (a)", 16}, {"Relation q (kept)", 4}, {"as above", 3}});
    // A range is asked of the rows kept, and is none of the sixteen.
    many = view;
    for (int i = 1; i <= 20; i++) many += std::format("r({}, x) :- q(y, x), y < {}. ", i, i);
    query(many + "r(0, x) :- q(5, x).", {{"Index Scan t (a)", 1}, {"Relation q (kept)", 20}});
    // As many ways to the tables as no statement could go.
    std::string ways = "r(a, b) :- q40(a, b). q0(a, b) :- t(a: a, b: b), a < 9. ";
    for (int i = 0; i < 40; i++) ways += std::format("q{}(a, b) :- q{}(a, b), q{}(a, _). ", i + 1, i, i);
    query(ways, {{"Scan t", 1}});
    query(ways, {}, "WHERE a = 3");
    std::string apart = "r(a, b) :- q40(a, b). q0(a, b) :- t(a: a, b: b), a < 9. ";
    for (int i = 0; i < 40; i++) apart += std::format("q{}(a, b) :- q{}(a, b), !q{}(b, a). ", i + 1, i, i);
    query(apart, {{"Scan t", 1}});

    // In a frame: found by what is equal, or read again; a relation of one reader too.
    query("q(x + 1, y) :- e(a: x, b: y). r(a, n) :- t(a: a), n = count : { q(a, _) }.", {{"Kept Rows (statement's index: ", 1}}, "WHERE p.a IN (3, 5, 290)");
    query("q(x + 1, y) :- e(a: x, b: y). r(a, n) :- t(a: a), n = count : { q(a, _) }.", {{"Kept Rows", 0}, {"Hash Left Join", 1}, {"Aggregate (1 keys", 1}});
    query("q(x + 1) :- e(a: x). r(a, 0) :- t(a: a), !q(a).", {});
    query(two + "r(a, n) :- t(a: a, b: b), n = count : { q(a, y), y > b }.", {});
    query("q(x, n) :- t(a: x), n = sum b : { e(a: x, b: b) }, x < 200. r(a, n) :- t(a: a), n = count : { q(b, m), b < a, m < a * 5 }.", {{"Kept Rows\n", 1}});
    query("q(x, n) :- t(a: x), n = sum b : { e(a: x, b: b) }, x < 200. r(a, n) :- t(a: a), n = sum m : { q(a, m) }.", {{"Kept Rows", 0}, {"Index Scan t (a)", 1}}, "WHERE p.a IN (3, 5, 290)");
    query("q(c, n) :- t(a: n, c: c), n > 5. r(a, n) :- t(a: a, c: c), n = count : { q(c, m), m < a }.", {});
    query("q(x + 1, y) :- t(a: x, b: y). r(a, n) :- t(a: a), n = count : { q(a, _) }.", {{"Kept Rows (statement's index: ", 1}}, "WHERE p.a IN (3, 5, 290)");
    query(two + "r(a, n) :- t(a: a), n = count : { q(x, _), x < a }. r(x, 0) :- q(x, _).", {{"Kept Rows", 0}, {"Relation q (kept)", 2}});
    query("q(x + 1) :- e(a: x). r(x, a) :- q(x), t(a: a), x < a, a < 9.", {{"Kept Rows", 0}});         // no frame
    query("q(m, n) :- t(b: m), n = count : { t(b: m) }. w(m, b) :- t(a: b, b: m). r(a, n) :- t(a: a), a < 50, n = count : { q(m, _), w(m, b), b < a }.", {{"Kept Rows\n", 1}});
    query("q(x, z) :- t(a: x, b: y), t(a: y, b: z). r(a, n) :- t(a: a), n = count : { q(x, _), x < a }.", {});
    // By a key before by a range that is the frame's.
    query("r(a, n) :- t(a: a, b: b), n = count : { t(a: c, b: b), c < a }.", {{"Scan t (statement's index: b)", 1}, {"Index Scan", 0}});
    query("r(a, n) :- t(a: a), n = count : { t(a: c), c < a }.", {{"Index Scan t (range of a)", 1}});
    query("r(a, n) :- t(a: a, b: b), n = count : { t(a: c, b: b), c < 7 }.", {{"Index Scan t (range of a)", 1}});

    // Past work_mem: a spill, and no index of what is more than it.
    const std::vector<std::string> large{
        of(two + "r(x, y) :- q(x, y), x < y. r(x, y) :- q(y, x), x > 200.", "ORDER BY p"), of(two + "r(x, y) :- q(x, y), !q(y, x).", "ORDER BY p"),
        of("q(x * 2 / 2, y, c) :- e(a: x, b: y), t(a: y, c: c). r(a, n, m) :- t(a: a), a < 40, n = count : { q(a, _, _) }, m = max c : { q(a, _, c) }.", "ORDER BY p")};
    for (const auto& q: large) {
        exec(*db, "SET work_mem = '4MB'");
        const std::string all = rows(*db, q);
        exec(*db, "SET work_mem = '64kB'");
        INFO(q);
        CHECK(all.size() > 100);
        CHECK(rows(*db, q) == all);
    }
    exec(*db, "RESET work_mem");
}

// An aggregate of a rule is computed once for each row outside, or for all of them at once.
TEST_CASE("program query: an aggregate with a group for each row outside", "[sql][program-query]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE o(a int PRIMARY KEY, b int NOT NULL, f double precision NOT NULL, c text NOT NULL)");
    exec(*db, "INSERT INTO o SELECT g, g % 50, CASE g % 5 WHEN 0 THEN '-0'::float8 WHEN 1 THEN 0 WHEN 2 THEN 'NaN' ELSE g % 7 END, 's' || g % 20 FROM generate_series(1, 1200) g");
    exec(*db, "CREATE TABLE k(g int NOT NULL, v int NOT NULL, f double precision NOT NULL, c text)");
    exec(*db, "INSERT INTO k SELECT g * 7 % 900, g % 11 - 5, CASE g % 3 WHEN 0 THEN '-0'::float8 WHEN 1 THEN 'NaN' ELSE g % 4 END, CASE WHEN g % 4 > 0 THEN 's' || g % 13 END FROM generate_series(1, 3000) g");
    exec(*db, "CREATE COLLATION ci (provider = icu, locale = 'und-u-ks-level2', deterministic = false)");
    exec(*db, "CREATE TABLE w(a int PRIMARY KEY, c text COLLATE ci NOT NULL)");
    exec(*db, "INSERT INTO w SELECT g, CASE WHEN g % 2 = 0 THEN 'S' ELSE 's' END || g % 9 FROM generate_series(1, 300) g");
    const auto lines = [](const std::string& p, std::string_view what) {
        int n = 0;
        for (size_t at = 0; (at = p.find(what, at)) != p.npos; at++) n++;
        return n;
    };
    const auto query = [&](const std::string& program, int groups, int each, const std::string& rest = "") {
        const std::string q = of(program, rest + " ORDER BY p"), p = plan(*db, q);
        INFO(q + "\n" + p);
        CHECK(same(*db, q));
        CHECK(lines(p, "Hash Left Join") == groups);
        CHECK(lines(p, "Lateral (per row)") == each);
    };
    // Every kind, with values outside that have no group: 0 of a count and a sum, no row of the others.
    for (const char* is: {"n = count : { k(g: a) }", "n = sum v : { k(g: a, v: v) }", "n = min v : { k(g: a, v: v) }", "n = max v : { k(g: a, v: v) }", "n = mean v : { k(g: a, v: v) }",
                          "n = sum to_float(v) : { k(g: a, v: v) }", "n = count : { k(g: a, v: b) }", "n = count : { k(g: a, v: v, c: c), v > 0 }", "n = count : { k(g: a, c: c), !w(c: c) }"}) {
        const std::string r = std::format("r(a, n) :- o(a: a, b: b), {}.", is);
        query(r, 1, 0);
        query(r, 0, 1, "WHERE p.a = 7");                            // one row outside: its rows by an index
        query(r, 0, 1, "WHERE p.a = 1199");                         // (no group)
    }
    CHECK(rows(*db, "SELECT min(n), count(*) FROM (" + of("r(a, n) :- o(a: a), n = count : { k(g: a) }.") + ") c") == "0,1200");
    CHECK(rows(*db, "SELECT count(*) FROM (" + of("r(a, n) :- o(a: a), n = max v : { k(g: a, v: v) }.") + ") c") == "899");
    // By a value computed, one found in two ways, a constant, by one that is compared otherwise too.
    query("r(a, n) :- o(a: a), x = a + 1, n = count : { k(g: x) }.", 1, 0);
    query("r(a, n) :- o(a: a), x = 7, n = count : { k(g: a, v: v), v < x }.", 1, 0);
    query("r(a, n) :- o(a: a, b: b), n = count : { k(g: a, v: v), v < b }.", 0, 1);
    query("r(a, n) :- o(a: a, b: b), n = sum v + b : { k(g: a, v: v) }.", 0, 1);
    query("r(a, n) :- o(a: a), a < 50, n = count : { k(g: g), g < a }.", 0, 1);
    query("r(a, n) :- o(a: a), n = count : { k(v: a), k(g: a) }.", 1, 0);
    // What is equal though its bytes differ.
    query("r(a, n) :- o(a: a, f: f), n = count : { k(g: _, v: _, f: f) }.", 1, 0);
    query("r(a, n) :- o(a: a, c: c), n = count : { k(g: _, c: c) }.", 1, 0);
    query("r(a, n) :- w(a: a, c: c), n = count : { o(a: _, c: c) }.", 1, 0);
    query("r(a, n) :- o(a: a, c: c), n = count : { w(a: _, c: c) }.", 1, 0);
    // Witnesses; a choice; two aggregates, the second by the first; one within another.
    query(".decl r(a: number, n: number, f: float) .output r r(a, n, f) :- o(a: a), n = max v : { k(g: a, v: v, f: f) }.", 1, 0);
    query(".decl r(a: number, v: number, f: float) .output r r(a, v, f) :- o(a: a), v = pick x by a : { k(g: a, v: x, f: f) }.", 0, 1);         // drawn by a number that is made outside
    query("r(a, n, m) :- o(a: a), n = max v : { k(g: a, v: v) }, m = count : { o(a: _, b: n) }.", 2, 0);
    query("r(a, n, m) :- o(a: a), n = max v : { k(g: a, v: v) }, m = count : { o(a: _, b: n) }.", 0, 2, "WHERE p.a = 7");
    query("r(a, n) :- o(a: a), n = sum m : { k(g: a, v: v), m = count : { o(a: _, b: v) } }.", 2, 0);
    // A relation that only the aggregate reads has one reader, whichever way it goes; one that others read too is kept.
    const auto reads = [&](const std::string& program, int kept, const std::string& rest = "") {
        const std::string q = of(program, rest + " ORDER BY p"), p = plan(*db, q);
        INFO(q + "\n" + p);
        CHECK(same(*db, q));
        CHECK(lines(p, "(kept)") == kept);
        CHECK(lines(p, "Scan k") == 1);
    };
    const std::string q = "q(g, s) :- k(g: g, v: v), s = v / 2. ";
    reads(q + "r(a, n) :- o(a: a), n = count : { q(a, _) }.", 0);
    reads(q + "r(a, n) :- o(a: a), n = count : { q(a, _) }.", 0, "WHERE p.a = 7");
    reads(q + "r(a, n) :- o(a: a), n = count : { q(a, _) }. r(a, 0) :- q(a, _).", 2);
    // Past work_mem.
    for (const char* is: {"n = count : { k(g: a) }", "n = max c : { k(g: a, c: c) }"}) {
        const std::string large = of(std::format("r(a, n) :- o(a: a), {}.", is), "ORDER BY p"), all = rows(*db, large);
        exec(*db, "SET work_mem = '64kB'");
        CHECK(rows(*db, large) == all);
        exec(*db, "RESET work_mem");
    }
    // One within another, as deep as a program may have them: not twice as much for each.
    std::string deep = "n0 = count : { o(a: _, b: b0) }";
    for (int i = 1; i < 40; i++) deep = std::format("n{0} = sum n{1} : {{ o(a: b{1}, b: b{0}), {2} }}", i, i - 1, deep);
    CHECK(same(*db, of("r(b, n) :- k(g: b), b < 5, b39 = b, n = n39, " + deep + ".", "ORDER BY p")));
    // Relations one over another by aggregates: each is written once.
    std::string chain = "r(a, n) :- q30(a, n). q0(g, v) :- k(g: g, v: v). ";
    for (int i = 0; i < 30; i++) chain += std::format("q{}(a, n) :- o(a: a), a < 40, n = count : {{ q{}(a, _) }}. ", i + 1, i);
    CHECK(same(*db, of(chain, "ORDER BY p")));
    // (the aggregates of a relation that is written by itself are within none)
    const std::string five = of("r(a, n) :- q5(a, n). q0(g, v) :- k(g: g, v: v). q1(a, n) :- o(a: a), n = count : { q0(a, _) }. q2(a, n) :- o(a: a), n = count : { q1(a, _) }. "
                                "q3(a, n) :- o(a: a), n = count : { q2(a, _) }. q4(a, n) :- o(a: a), n = count : { q3(a, _) }. q5(a, n) :- o(a: a), n = count : { q4(a, _) }.");
    INFO(plan(*db, five));
    CHECK(lines(plan(*db, five), "Hash Left Join") == 5);
    // A relation read by one that an aggregate asks in two ways is read by that one only.
    reads("q0(g, s) :- k(g: g, v: v), s = v / 2. q(g, s) :- q0(g, s), s > 0. r(a, n) :- o(a: a), n = count : { q(a, _) }. r(a, 0) :- q(a, _). r(a, 1) :- q0(a, _).", 4);
    // A view of it for each row of a query: the groups are made once.
    exec(*db, "CREATE VIEW counts AS DATALOG $$r(a, n) :- o(a: a), n = count : { k(g: a) }.$$");
    CHECK(rows(*db, "SELECT x, (SELECT coalesce(sum(n), 0) FROM counts WHERE a < x) FROM generate_series(1, 40) x") ==
          rows(*db, "SELECT x, (SELECT count(*) FROM (SELECT DISTINCT * FROM k) d WHERE d.g < x AND d.g > 0) FROM generate_series(1, 40) x"));
}

// A program's texts are their bytes, whatever collations the columns have.
TEST_CASE("program query: texts of columns with collations", "[sql][program-query]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE COLLATION ci (provider = icu, locale = 'und-u-ks-level2', deterministic = false)");
    exec(*db, "CREATE COLLATION de (provider = icu, locale = 'de')");
    exec(*db, "CREATE TABLE w(a int PRIMARY KEY, c text COLLATE ci NOT NULL, d varchar(9) COLLATE de NOT NULL)");
    exec(*db, "INSERT INTO w VALUES (1, 'S1', 'B'), (2, 's1', 'a'), (3, 's1', 'C'), (4, 't', 's1')");
    exec(*db, "CREATE TABLE many(a int PRIMARY KEY, d varchar(9) NOT NULL, e text COLLATE de NOT NULL)");
    exec(*db, "INSERT INTO many SELECT g, 'd' || g, 'e' || g FROM generate_series(1, 500) g");
    exec(*db, "CREATE INDEX ON many(d); CREATE INDEX ON many(e)");
    // A collation that tells all texts apart leaves its index to an equality, and a varchar given as a text is the column still.
    for (const auto& [q, by]: std::map<std::string, std::string>{{of("r(a) :- many(a: a, e: \"e7\")."), "Index Scan many (e)"},
                                                                 {of("r(a) :- many(a: a, d: \"d7\")."), "Index Scan many (d)"},
                                                                 {of("r(a) :- many(a: a, d: d), d < \"d12\"."), "Index Scan many (range of d)"},
                                                                 {of("r(a, d) :- many(a: a, d: d).", "WHERE d = 'd7'"), "Index Scan many (d)"},
                                                                 {of("r(a, d) :- many(a: a, d: d).", "WHERE d >= 'd98'"), "Index Scan many (range of d)"},
                                                                 {of("r(a) :- many(a: a, e: e), e < \"e12\"."), "Index Scan many (range of e)"}}) {
        INFO(q + "\n" + plan(*db, q));
        CHECK(plan(*db, q).contains(by));
        CHECK(same(*db, q + " ORDER BY p"));
    }
    for (int indexes = 0; indexes < 2; indexes++) {
        const auto query = [&](const std::string& program, std::string_view is, const std::string& rest = "") {
            const std::string q = of(program, rest + " ORDER BY p");
            CHECK(same(*db, q));
            CHECK(rows(*db, q) == is);
        };
        query("r(a) :- w(a: a, c: \"s1\").", "2 3");
        query("r(a) :- w(a: a, c: c), c = \"s1\".", "2 3");
        query("r(a) :- w(a: a, c: c), c != \"s1\".", "1 4");
        query("r(a) :- w(a: a, c: c), c < \"a\".", "1");
        query("r(a) :- w(a: a, d: d), d < \"a\".", "1 3");
        query("r(n, m) :- n = max d : { w(d: d) }, m = min d : { w(d: d) }.", "s1,B");
        query("r(c, n) :- w(c: c), n = count : { w(c: c, a: _) }.", "S1,1 s1,2 t,1");
        query("r(a, b) :- w(a: a, c: c), w(a: b, c: c), a < b.", "2,3");
        query("r(a, b) :- w(a: a, c: c), w(a: b, d: c).", "2,4 3,4");
        query("r(a) :- w(a: a, c: c), !q(c). q(\"s1\").", "1 4");
        query("r(a, c) :- w(a: a, c: c).", "2,s1 3,s1", "WHERE c = 's1'");
        query("r(a, d) :- w(a: a, d: d).", "1,B 3,C", "WHERE d < 'a'");
        exec(*db, "CREATE INDEX ON w(c); CREATE INDEX ON w(d)");
    }
}

// The same of SQL's subqueries over what is no table: as over a table of its rows.
TEST_CASE("program query: rows kept for a subquery's frames", "[sql][program-query]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE COLLATION ci (provider = icu, locale = 'und-u-ks-level2', deterministic = false)");
    exec(*db, "CREATE TABLE o(a int, f double precision, m numeric, x text COLLATE ci)");
    exec(*db, "INSERT INTO o VALUES (1, 0, 1.0, 'a'), (2, '-0', 1.00, 'A'), (NULL, NULL, NULL, NULL), (4, 'NaN', 'NaN', 'b'), (5, 1, 2, 'B'), (6, 7, 8, 'zz'), (1, 0, 1.0, 'a')");
    exec(*db, "CREATE VIEW v AS SELECT a, f, m, x, count(*) AS n FROM o GROUP BY a, f, m, x UNION ALL SELECT a, f, m, x, 100 FROM o");
    exec(*db, "CREATE TABLE w(a int, f double precision, m numeric, x text COLLATE ci, n bigint)");
    exec(*db, "INSERT INTO w SELECT * FROM v");
    for (const char* cond: {"v.a = o.a", "v.f = o.f", "v.m = o.m", "v.x = o.x", "v.a = o.a AND v.x = o.x", "v.a = o.f", "v.a = o.a + 1", "v.a + 1 = o.a", "v.a < o.a", "v.a = o.a AND v.n > o.a",
                            "v.a IS NOT DISTINCT FROM o.a", "v.a = o.a OR v.x = o.x"}) {
        const std::string q = std::format("SELECT a, (SELECT sum(n) FROM v WHERE {0}) AS s, EXISTS (SELECT 1 FROM v WHERE {0} AND n < 100) AS e, "
                                          "(SELECT count(*) FROM v, v AS z WHERE z.n = v.n AND {0}) AS z FROM o ORDER BY 1, 2, 3, 4",
                                          cond);
        std::string over = q;
        for (size_t at = 0; (at = over.find("FROM v", at)) != over.npos;) over.replace(at, 6, "FROM w AS v");
        for (size_t at = 0; (at = over.find(", v AS z", at)) != over.npos;) over.replace(at, 8, ", w AS z");
        INFO(q);
        INFO(plan(*db, q));
        CHECK(rows(*db, q) == rows(*db, over));
    }
    const std::string p = plan(*db, "SELECT a, (SELECT sum(n) FROM v WHERE v.a = o.a) FROM o, LATERAL (SELECT n FROM v WHERE v.a = o.a) z");
    INFO(p);
    CHECK(p.contains("Scan o (statement's index: a)"));
    const std::string by = plan(*db, "SELECT a, z.f FROM o, LATERAL (SELECT sum(f) AS f FROM v WHERE v.n = o.a) z");
    INFO(by);
    CHECK(by.contains("Kept Rows (statement's index: n)"));
    // A range goes down to a table's index through a join of tables, and not into one whose other input is computed for each row.
    exec(*db, "CREATE TABLE t(a int PRIMARY KEY, b int NOT NULL)");
    exec(*db, "INSERT INTO t SELECT g, g % 7 FROM generate_series(1, 300) g");
    exec(*db, "CREATE VIEW joined AS SELECT x.a, y.b FROM t x JOIN t y ON y.a = x.b");
    exec(*db, "CREATE VIEW sums AS SELECT x.a, x.b, z.n FROM t x, LATERAL (SELECT sum(y.b) AS n FROM t y WHERE y.b = x.b) z");
    const auto within = [&](const std::string& from, std::string_view has, std::string_view not_) {
        const std::string q = "SELECT o.a, z.n FROM t o, LATERAL (SELECT count(*) AS n FROM " + from + ") z";
        const std::string p = plan(*db, q);
        INFO(q + "\n" + p);
        CHECK(p.contains(has));
        CHECK_FALSE(p.contains(not_));
        std::string over = q;
        for (const char* view: {"joined", "sums"}) {
            if (const size_t at = over.find(view); at != over.npos) over.replace(at, std::string_view(view).size(), std::string("(SELECT * FROM ") + view + " OFFSET 0)");
        }
        CHECK(rows(*db, q + " ORDER BY 1") == rows(*db, over + " ORDER BY 1"));
    };
    within("joined v WHERE v.a < o.a", "Index Scan t (range of a)", "Kept Rows");
    within("sums v WHERE v.a < o.a", "Kept Rows\n", "(range of a)");
    within("sums v WHERE v.a = o.a", "Index Scan t (a)", "Kept Rows");
    within("sums v WHERE v.b = o.a", "->  Scan t (statement's index: b)", "Kept Rows");
    const std::string both = plan(*db, "SELECT o.a, z.n FROM t o, LATERAL (SELECT count(*) AS n FROM sums v WHERE v.b = o.a) z");
    CHECK(both.find("statement's index: b") != both.rfind("statement's index: b"));                  // the view's x as well as its y
    within("sums v, joined w WHERE w.b = v.a AND w.a < o.a", "Kept Rows\n", "never");
    within("(SELECT b + 1 AS c FROM t) v WHERE v.c < o.a", "Scan t", "Kept Rows");               // a table is not copied
    within("(SELECT a FROM t WHERE a < 5 UNION ALL SELECT o.a + 1) v WHERE v.a + 1 = o.a + 2", "Union All", "Kept Rows");       // it reads the frame itself
    within("generate_series(1, 9) v(c) WHERE v.c < o.a", "Function Scan", "Kept Rows");
    within("(DATALOG $$r(x) :- t(a: x), x < 9. r(x) :- r(y), t(a: y, b: x).$$) v WHERE v.x < o.a", "Relation r (recursive)", "Kept Rows");       // it runs once
    within("(DATALOG $$r(x) :- t(a: x), x < 9. r(x) :- r(y), t(a: y, b: x).$$) v WHERE v.x + 1 = o.a", "Kept Rows (statement's index: x)", "asked");
    // What each run gives anew is not kept.
    exec(*db, "CREATE SEQUENCE s");
    exec(*db, "CREATE VIEW fresh AS SELECT a, nextval('s') AS n FROM o UNION ALL SELECT 1, 0");
    CHECK(rows(*db, "SELECT count(DISTINCT z.n) FROM generate_series(1, 5) g, LATERAL (SELECT max(n) AS n FROM fresh WHERE a = g % 1 + 1) z") == "5");
    CHECK(rows(*db, "WITH RECURSIVE c(k) AS (SELECT 1 UNION ALL SELECT k + 1 FROM c WHERE k < 6 AND (SELECT count(*) FROM (SELECT k AS j UNION ALL SELECT 0) q WHERE q.j = c.k) = 1) "
                    "SELECT count(*) FROM c") == "6");
    // A statement prepared is run again with the rows of then.
    auto st = db->prepare("SELECT sum((SELECT sum(n) FROM v WHERE v.a = o.a)) FROM o");
    REQUIRE(st);
    const auto run = [&] {
        REQUIRE(st->step());
        const std::string r = format(st->column(0)).value_or("NULL");
        st->reset();
        return r;
    };
    const std::string before = run();
    exec(*db, "INSERT INTO o VALUES (4, 1, 1, 'q')");
    CHECK(run() != before);
}

// Q1 of random programs: tables with keys, indexes, equal rows and NULLs; relations over them.
TEST_CASE("program query: recursion", "[sql][program-query]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE e(a int NOT NULL, b int NOT NULL, w int)");        // a graph with circles; no index
    exec(*db, "INSERT INTO e SELECT g, (g * 7 + 3) % 60, g % 4 FROM generate_series(0, 59) g");
    exec(*db, "INSERT INTO e SELECT g, (g * 5 + 1) % 60, NULL FROM generate_series(0, 59, 3) g");
    exec(*db, "CREATE TABLE i(a int, b int, PRIMARY KEY (a, b))");             // the same edges, found by an index
    exec(*db, "INSERT INTO i SELECT DISTINCT a, b FROM e");
    exec(*db, "CREATE TABLE n(k bigint PRIMARY KEY, up bigint, name text NOT NULL, d date NOT NULL, m numeric NOT NULL)");      // a tree
    exec(*db, "INSERT INTO n SELECT g, CASE WHEN g > 0 THEN (g - 1) / 3 END, 'n' || g % 10, date '2026-01-01' + g % 5, g / 4.0 FROM generate_series(0, 80) g");
    exec(*db, "CREATE INDEX ON n(up)");

    const auto query = [&](const std::string& program, const std::string& rest = "") {
        INFO(program);
        CHECK(same(*db, of(program, rest + " ORDER BY p")));
    };
    for (const char* edges: {"e(a: x, b: y)", "i(a: x, b: y)"}) {
        const std::string E = std::format("g(x, y) :- {}. ", edges);
        const std::string z = std::string(edges).substr(0, 1);
        // To the right, to the left, twice itself, with the table in the rule and with a relation.
        query(std::format("p(x, y) :- {0}(a: x, b: y). p(x, z) :- p(x, y), {0}(a: y, b: z).", z));
        query(std::format("p(x, y) :- {0}(a: x, b: y). p(x, z) :- {0}(a: x, b: y), p(y, z).", z));
        query(std::format("p(x, y) :- {0}(a: x, b: y). p(x, z) :- p(x, y), p(y, z).", z));
        query(E + "p(x, y) :- g(x, y). p(x, z) :- p(x, y), g(y, z).");
        query(E + "p(x, y) :- g(x, y), x < 9. p(x, z) :- p(x, y), p(y, z), p(z, _).");
        // Of the same generation: between two tables.
        query(std::format("s(x, y) :- {0}(a: q, b: x), {0}(a: q, b: y), x != y. s(x, y) :- {0}(a: a, b: x), s(a, b), {0}(a: b, b: y).", z));
        // Several relations, each of the others.
        query(std::format(".output odd odd(x, y) :- {0}(a: x, b: y). odd(x, z) :- even(x, y), {0}(a: y, b: z). even(x, z) :- odd(x, y), {0}(a: y, b: z).", z));
        query(std::format(".output a a(x) :- b(x), x > 3. a(x) :- c(x). b(y) :- c(x), {0}(a: x, b: y). c(x) :- a(y), {0}(a: y, b: x), x % 3 != 1. c(1). b(7).", z));
    }
    // An atom with equal variables, with a constant, with an expression, twice the same; none that binds anything.
    query("p(x, y) :- i(a: x, b: y). p(x, z) :- p(x, y), i(a: y, b: z), p(z, z).");
    query("p(x, y) :- i(a: x, b: y). p(x, y) :- p(y, 3), p(3, x).");
    query("p(x, y) :- i(a: x, b: y), x < 20. p(x, y + 1) :- p(x, y), y < 30, !p2(x, y). p2(x, y) :- i(a: x, b: y), y > 9.");
    query("p(x, y) :- i(a: x, b: y), x < 20. p(y, x) :- i(a: x, b: y), p(x, y * 2).");
    query("p(x) :- i(a: x, b: 4). p(y) :- p(x), p(x), i(a: x, b: y), y > 20.");
    query("p(x) :- i(a: x, b: 4). p(y) :- p(_), i(a: y, b: 7). p(y) :- p(5), i(a: y, b: 8). p(y) :- p(x), p(z), y = (x + z) % 41.");
    query("p(0). p(x + 1) :- p(x), x < 300.");
    query("p(0, \"\"). p(x + 1, cat(s, to_string(x % 3))) :- p(x, s), x < 30.");
    query("p(1.5). p(x / 2.0) :- p(x), x > 0.001.");
    query("p(0). p(100 / x) :- p(x). p(x - 7) :- p(x), x > -30. p(x + 50) :- p(x), x < 0.");
    query(".decl p(u: unsigned) .decl r(t: symbol) .output r p(1u). p(x * 3u) :- p(x), x < 9223372036854775808u. r(to_string(x)) :- p(x).");
    // Other types, a table's rows among those of the rules.
    query("p(k, t) :- n(k: k, name: t), k > 75. p(u, t) :- p(k, t), n(k: k, up: u).");
    query("p(k, d, m) :- n(k: k, d: d, m: m), k > 60. p(u, d, m) :- p(k, d, _), n(k: k, up: u), n(k: u, m: m).");
    query("p(d, k) :- n(k: k, d: d), k < 2. p(d, k) :- p(d, j), n(k: k, up: j, d: d).");
    query(".table i(a, b) .decl r(a: number, b: number) .output r i(a, c) :- i(a, b), i(b, c), a < 5. r(a, b) :- i(a, b).");
    // What is not of it: absences, aggregates, a range, of tables and of relations; what rests on it.
    query("p(x, y) :- i(a: x, b: y). p(x, z) :- p(x, y), i(a: y, b: z), !e(a: x, b: z), !q(z). q(x) :- e(a: x, w: 2).");
    query("p(x, 0) :- i(a: x, b: 4). p(y, n) :- p(x, _), i(a: x, b: y), n = count : { e(a: y) }.");
    query("p(x, 0) :- i(a: x, b: 4). p(y, n) :- p(x, _), i(a: x, b: y), n = sum w : { q(y, w) }. q(a, w + 1) :- e(a: a, w: w).");
    query("p(0). p(y) :- p(x), y = range(x, x + 4), y < 50.");
    query("p(0). p(y) :- p(x), y = range(0, x + 4), i(a: x, b: y).");
    query("r(x, n) :- p(x, _), n = count : { p(x, _) }. p(x, y) :- i(a: x, b: y). p(x, z) :- p(x, y), i(a: y, b: z), z < 40.");
    query("r(x) :- n(k: x), !p(0, x). p(k, c) :- n(k: c, up: k). p(x, z) :- p(x, y), p(y, z), y != 2.");
    query("r(x) :- p(x, y), p(y, x), x < y. p(x, y) :- i(a: x, b: y). p(x, z) :- p(x, y), i(a: y, b: z).");
    // A recursion over another one.
    query("o(x, y) :- p(x, y), !p(y, x). o(x, z) :- o(x, y), o(y, z). p(x, y) :- i(a: x, b: y), x < y. p(x, z) :- p(x, y), i(a: y, b: z), z > 30.");
    query(".output r r(x, y) :- o(x, y), p(y, x). o(x, y) :- p(y, x). o(x, z) :- o(x, y), p(y, z). p(x, y) :- i(a: x, b: y). p(x, z) :- p(x, y), i(a: y, b: z), z > 30.");
    // Nothing to begin with, and a step that makes nothing.
    query("p(x) :- i(a: x, b: 1000). p(y) :- p(x), i(a: x, b: y).");
    query("p(x) :- i(a: x). p(y) :- p(x), i(a: x, b: y), y > 1000.");
    query(".decl p(x: number) p(x) :- p(x). r(x) :- p(x). r(4). .output r");

    const std::string path = "p(x, y) :- i(a: x, b: y). p(x, z) :- p(x, y), i(a: y, b: z).";
    const std::string in = "(DATALOG $$" + path + "$$) p";
    // From outside.
    for (const char* q: {"WHERE x = 5", "WHERE y = 7", "WHERE x = 5 AND y = 7", "WHERE x < 3 AND y > 50", "WHERE x IN (1, 9) AND x + y > 60", "WHERE x = 5000"}) query(path, q);
    const auto both = [&](const std::string& q) { CHECK(same(*db, q)); };
    both("SELECT i.a, count(*) FROM i JOIN " + in + " ON p.x = i.b GROUP BY i.a ORDER BY 1");
    both("SELECT i.a, p.y FROM i LEFT JOIN " + in + " ON p.x = i.b AND p.y = 9 WHERE i.a < 9 ORDER BY 1, 2");
    both("SELECT a, (SELECT sum(y) FROM " + in + " WHERE p.x = i.a AND p.y < 30) FROM i WHERE b < 20 ORDER BY 1, 2");
    both("SELECT a, EXISTS (SELECT FROM " + in + " WHERE p.x = i.a AND p.y = i.b + 1) FROM i ORDER BY 1, 2");
    both("SELECT p.x, q.y FROM " + in + ", (DATALOG $$" + path + "$$) q WHERE p.y = q.x AND p.x = 3 AND q.y < 9 ORDER BY 1, 2");
    CHECK(rows(*db, "SELECT count(*) FROM (SELECT * FROM " + in + " LIMIT 7) l") == "7");

    // A plan that is run again has nothing of its last run.
    auto st = db->prepare("SELECT count(*) FROM " + in + " WHERE x = $1");
    REQUIRE(st);
    const auto count = [&](int64_t x) {
        st->reset();
        REQUIRE(st->bind(1, Value::of_int(TypeId::int8, x)));
        const auto more = st->step();
        REQUIRE(more);
        REQUIRE(*more);
        return st->column(0).i;
    };
    const int64_t before = count(5);
    CHECK(count(1000) == 0);
    exec(*db, "INSERT INTO i VALUES (1000, 5)");
    CHECK(count(1000) >= before);
    exec(*db, "DELETE FROM i WHERE a = 1000");
    CHECK(count(1000) == 0);
    CHECK(count(5) == before);

    // Long, and with enough rows to be compiled.
    exec(*db, "CREATE TABLE c(a int PRIMARY KEY, b int NOT NULL); INSERT INTO c SELECT g, g + 1 FROM generate_series(0, 299) g");
    both("SELECT count(*), sum(x), sum(y) FROM (DATALOG $$p(x, y) :- c(a: x, b: y). p(x, z) :- p(x, y), c(a: y, b: z).$$) p");
    both("SELECT count(*), sum(x), sum(y) FROM (DATALOG $$p(x, y) :- c(a: x, b: y). p(x, z) :- p(x, y), p(y, z).$$) p");
    both("SELECT count(*), sum(x), max(s) FROM (DATALOG $$p(x, y, s) :- c(a: x, b: y), s = to_string(x). p(x, z, cat(\"s\", s)) :- p(x, y, s), p(y, z, _), strlen(s) < 6.$$) p");

    // What is asked of a relation goes by its index; the table by its own.
    const auto has = [&](const std::string& q, std::initializer_list<std::string_view> parts) {
        const std::string p = plan(*db, q);
        INFO(q + "\n" + p);
        for (const auto x: parts) CHECK((x.starts_with('!') ? !p.contains(x.substr(1)) : p.contains(x)));
    };
    exec(*db, "INSERT INTO i SELECT g, g FROM generate_series(1000, 11000) g");
    has(of(path), {"Relation p (recursive)", "Recursion (p)", "p, first rows", "New Rows of p", "Index Scan i (a)"});
    has(of(path, "WHERE x = 5"), {"Relation p[x] (recursive; asked by x)", "Recursion (p[x], ?p[x])", "New Rows of ?p[x]", "Index Scan i (a)", "!Scan i\n"});
    // (The rows of a question that was asked say that it was: the rule does not look.)
    has(of(path, "WHERE x = 5"), {"!Relation ?p[x]", "!Lookup in ?p[x]"});
    has(of("p(x, y) :- i(a: x, b: y). p(x, z) :- p(x, y), p(y, z)."), {"Lookup in p (x)", "Lookup in p (y)"});
    has(of("r(x) :- p(x, y), p(y, x). " + path + " .output r"), {"Recursion (p)", "Recursion (p), as above", "Lookup in p (x, y)"});
}

// A question to a recursion: its rows with some values are derived, not all of them (docs/query-core-design.md, 9, "A question to a
// recursion").
TEST_CASE("program query: questions to a recursion", "[sql][program-query]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE e(a int NOT NULL, b int NOT NULL, w int)");        // a graph with circles; no index
    exec(*db, "INSERT INTO e SELECT g, (g * 7 + 3) % 60, g % 4 FROM generate_series(0, 59) g");
    exec(*db, "INSERT INTO e SELECT g, (g * 5 + 1) % 60, NULL FROM generate_series(0, 59, 3) g");
    exec(*db, "CREATE TABLE i(a int, b int, PRIMARY KEY (a, b))");
    exec(*db, "INSERT INTO i SELECT DISTINCT a, b FROM e");
    exec(*db, "CREATE INDEX ON i(b)");
    exec(*db, "CREATE TABLE n(k bigint PRIMARY KEY, up bigint, name text NOT NULL)");           // a tree
    exec(*db, "INSERT INTO n SELECT g, CASE WHEN g > 0 THEN (g - 1) / 3 END, 'n' || g FROM generate_series(0, 120) g");
    exec(*db, "CREATE INDEX ON n(up)");
    exec(*db, "CREATE TABLE q(v bigint, t text)");
    exec(*db, "INSERT INTO q VALUES (5, 'n5'), (5, 'n7'), (NULL, NULL), (17, 'n17'), (70, 'none'), (23, 'n2')");

    const char* const programs[] = {
        "p(x, y) :- T(a: x, b: y). p(x, z) :- p(x, y), T(a: y, b: z).",
        "p(x, y) :- T(a: x, b: y). p(x, z) :- T(a: x, b: y), p(y, z).",
        "p(x, y) :- T(a: x, b: y). p(x, z) :- p(x, y), p(y, z).",
        "p(x, y) :- T(a: x, b: y), x != 5. p(x, z) :- p(x, y), p(y, w), p(w, z).",
        "p(x, y) :- T(a: q, b: x), T(a: q, b: y), x != y. p(x, y) :- T(a: a, b: x), p(a, b), T(a: b, b: y).",
        ".output p p(x, y) :- T(a: x, b: y). p(x, z) :- r(x, y), T(a: y, b: z). r(x, z) :- p(x, y), T(a: y, b: z), z > 20.",
        "p(x, y) :- T(a: x, b: y). p(x, y) :- p(y, x), x < 30. p(x, x) :- p(x, _), p(_, x).",
        "p(x, y) :- T(a: x, b: y). p(x, z) :- p(x, y), T(a: y, b: z), !p2(x, z), c = count : { T(a: z) }, c < 2. p2(x, y) :- T(a: y, b: x).",
        "p(x, y) :- T(a: x, b: y). p(x, y + 1) :- p(x, y), y < 70.",
        "p(x, y) :- T(a: x, b: y). p(x + 1, y) :- p(x, y), x < 70.",
        ".decl p(x: number, y: number) p(x, 7) :- T(a: x). p(5, y) :- p(y, 7), T(a: y, b: z), p(z, _).",
    };
    const char* const outside[] = {
        "WHERE x = 5", "WHERE y = 7", "WHERE x = 5 AND y = 7", "WHERE x = 5 AND y > 9", "WHERE x = y", "WHERE x = 1000", "WHERE x IN (4, 5)", "WHERE x = NULL",
    };
    for (const std::string table: {"e", "i"}) {
        for (std::string program: programs) {
            for (size_t at; (at = program.find("T(")) != std::string::npos;) program.replace(at, 1, table);
            INFO(program);
            for (const char* q: outside) CHECK(same(*db, of(program, std::string(q) + " ORDER BY p")));
            const std::string in = "(DATALOG $$" + program + "$$) p";
            CHECK(same(*db, "SELECT q.t, p.y FROM q JOIN " + in + " ON p.x = q.v ORDER BY 1, 2"));
            CHECK(same(*db, "SELECT q.t, p.x FROM q LEFT JOIN " + in + " ON p.y = q.v ORDER BY 1, 2"));
            CHECK(same(*db, "SELECT v, (SELECT count(*) || ' ' || sum(y) FROM " + in + " WHERE p.x = q.v) FROM q ORDER BY 1, 2"));
            CHECK(same(*db, "SELECT v, (SELECT string_agg(r.t, ' ' ORDER BY r.t) FROM " + in + " JOIN q r ON r.v = p.y WHERE p.x = q.v) FROM q ORDER BY 1, 2"));
            CHECK(same(*db, "SELECT v, EXISTS (SELECT FROM " + in + " WHERE p.x = q.v AND p.y = q.v + 2) FROM q ORDER BY 1, 2"));
        }
    }

    // One that is asked for a value has no others for a join to find by its index.
    exec(*db, "CREATE TABLE m(a int NOT NULL, b int NOT NULL); INSERT INTO m SELECT g % 3, g / 3 FROM generate_series(0, 299) g; CREATE INDEX ON m(a)");
    const std::string joined = of(".output r p(x, y) :- i(a: x, b: y). p(x, z) :- p(x, y), i(a: y, b: z). r(y) :- m(a: 1, b: y), p(5, y).", "ORDER BY p");
    CHECK(same(*db, joined));
    CHECK(rows(*db, joined) != "");
    CHECK(plan(*db, joined).contains("Relation p[x] (recursive; asked by x)"));
}

// What is counted in a rule (a LATERAL of its block) on the way of a question.
TEST_CASE("program query: questions through aggregates", "[sql][program-query]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE done(x int NOT NULL, v int NOT NULL); INSERT INTO done VALUES (30, 3), (31, 4), (32, 5), (33, 6), (7, 7)");
    exec(*db, "CREATE TABLE link(x int NOT NULL, k int NOT NULL); INSERT INTO link VALUES (1, 10), (2, 11), (3, 12), (4, 10), (5, 13), (30, 11)");
    exec(*db, "CREATE TABLE e(a int NOT NULL, b int NOT NULL); INSERT INTO e VALUES (10, 1), (11, 1), (11, 2), (12, 1), (12, 2), (12, 5)");
    exec(*db, "CREATE TABLE size(c int NOT NULL, y int NOT NULL); INSERT INTO size VALUES (0, 2), (1, 30), (1, 3), (2, 31), (2, 1), (3, 32), (8, 33)");
    const char* const programs[] = {
        // The count says which row of a table has the next question; what stands before it in the rule is asked last.
        "p(x, v) :- done(x: x, v: v). p(x, v) :- p(y, v), size(c: c, y: y), link(x: x, k: k), c = count : { e(a: k) }.",
        // It is over a value that a relation of the group gives.
        ".output p p(x, v) :- done(x: x, v: v). p(x, v) :- p(y, v), size(c: c, y: y), c = count : { e(a: k) }, q(x, k). q(x, k) :- link(x: x, k: k). "
        "q(x, k) :- p(x, k), k > 6.",
        // A count over a count.
        "p(x, v) :- done(x: x, v: v). p(x, v) :- p(y, v), size(c: d, y: y), link(x: x, k: k), c = count : { e(a: k) }, d = sum b : { e(a: 12, b: b), b > c }.",
        // A count that nothing asked depends on.
        "p(x, v) :- done(x: x, v: v). p(x, (v + c) % 9) :- p(y, v), link(x: x, k: k), c = count : { e(a: k) }, size(c: k - 9, y: y).",
    };
    for (const std::string program: programs) {
        INFO(program);
        for (const char* q: {"WHERE x = 1", "WHERE x = 2", "WHERE x = 3", "WHERE x = 5", "WHERE x = 30", "WHERE x = 2 AND v = 4", "WHERE v = 4"}) {
            CHECK(same(*db, of(program, std::string(q) + " ORDER BY p")));
        }
        const std::string p = plan(*db, of(program, "WHERE x = 1"));
        INFO(p);
        CHECK(p.contains("asked by x"));
    }
    // It is computed for a question where that makes the questions fewer, and not otherwise.
    const auto counts = [&](size_t i) { return rules_for(plan(*db, of(programs[i], "WHERE x = 1")), "?p[x]").contains("Aggregate"); };
    CHECK(counts(0));
    CHECK(counts(1));
    CHECK(counts(2));
    CHECK(!rules_for(plan(*db, of(programs[3], "WHERE x = 1")), "?p[x]").empty());
    CHECK(!counts(3));
    CHECK(rows(*db, of(programs[0], "WHERE x = 1 ORDER BY p")) != rows(*db, of(programs[0], "WHERE x = 5 ORDER BY p")));

    // A question for a value that is computed would ask for the next one, and so without an end: all rows are derived then.
    exec(*db, "CREATE TABLE b(x bigint NOT NULL); INSERT INTO b VALUES (1), (5), (13)");
    exec(*db, "CREATE TABLE y(v bigint NOT NULL); INSERT INTO y VALUES (1), (2)");
    const std::string grows = ".output p p(x, x) :- b(x: x). p(x, v) :- j = sum w + x : { y(v: w) }, p(j, v), s(x). s(x) :- b(x: x). s(x) :- p(x, _), x < 0.";
    CHECK(rows(*db, of(grows, "WHERE x = 1 ORDER BY p")) == "1,1 1,5 1,13");
    CHECK(!plan(*db, of(grows, "WHERE x = 1")).contains("asked by"));
    // What the plan that was given up has read counts for nothing: a relation with one reader, beside one that an index answers, is not
    // kept.
    exec(*db, "CREATE TABLE d(x bigint PRIMARY KEY); INSERT INTO d SELECT * FROM b");
    const std::string once = ".output r r(v) :- p(1, v), s2(1). p(x, x) :- s2(x). s2(x) :- d(x: x), x < 50. " + grows.substr(grows.find("p(x, v)"));
    CHECK(rows(*db, of(once, "ORDER BY p")) == "1 5 13");
    CHECK(!plan(*db, of(once)).contains("(kept)"));
}

// Records are numbers that the statement gives them, `ord` and `autoinc` are its counters, a choice keeps what came first.
TEST_CASE("program query: what counts in the order of the run", "[sql][program-query]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(a int PRIMARY KEY, b int NOT NULL, c text NOT NULL, d date NOT NULL)");
    exec(*db, "INSERT INTO t SELECT g, g % 4, 'c' || g % 3, date '2026-01-01' + g % 5 FROM generate_series(1, 24) g");
    exec(*db, "CREATE TABLE q(v bigint); INSERT INTO q VALUES (2), (2), (NULL), (5), (40)");

    const char* const programs[] = {
        ".type P = [x: number, y: symbol] .decl p(r: P) p([a, c]) :- t(a: a, b: 2, c: c). q(a, c) :- p([a, c]), p([a, _]). .output q",
        // Nothing, in a field that is read and in one that is not; equal ones are one.
        ".type P = [x: number, y: number] .decl p(k: number, r: P) p(a, [b, b]) :- t(a: a, b: b), b > 1. p(a, nil) :- t(a: a, b: 1). "
        ".decl q(k: number, n: number) q(a, n) :- p(a, r), n = count : { p(_, r) }. q(a, x) :- p(a, [x, _]). q(a, 0) :- p(a, nil). .output q",
        // Lists, made and taken apart in a recursion.
        ".type L = [h: number, t: L] .decl l(x: L, n: number) l(nil, 0). l([n, x], n + 1) :- l(x, n), n < 9. "
        ".decl has(x: L, h: number) has(x, h) :- l(x, _), x = [h, _]. has(x, h) :- l(x, _), x = [_, y], has(y, h). "
        ".decl q(n: number, h: number) q(n, h) :- l(x, n), has(x, h). .output q",
        ".type L = [h: number, t: L] .decl path(a: number, b: number, by: L) path(a, b, [a, [b, nil]]) :- t(a: a, b: b), b < a. path(a, c, [a, l]) :- t(a: a, b: b), b < a, path(b, c, l). "
        ".decl q(a: number, b: number) q(a, x) :- path(a, _, [_, [x, _]]). .output q",
        // Types with branches.
        ".type S = C { r: number } | R { w: number, h: number } .decl s(k: number, x: S) s(a, $C(b)) :- t(a: a, b: b), b < 2. s(a, $R(b, a)) :- t(a: a, b: b), b >= 2. "
        ".decl q(k: number, v: number) q(k, r) :- s(k, $C(r)). q(k, w * h) :- s(k, $R(w, h)). .output q",
        // A date in a record, compared with the column that it came from.
        ".type P = [x: number, y: symbol] .decl p(r: P) p([a, c]) :- t(a: a, c: c). .decl q(a: number, b: number) q(a, b) :- p([a, c]), p([b, c]), t(a: a, d: d), t(a: b, d: d). .output q",
        // One of two texts: whichever, they are told apart.
        ".decl q(n: number, one: number) q(n, 1) :- n = count : { t(c: x), t(c: y), ord(x) < ord(y) }. q(n, 2) :- n = count : { t(c: x), t(c: y), ord(x) = ord(y) }. .output q",
    };
    for (const std::string program: programs) {
        INFO(program);
        const std::string in = "(DATALOG $$" + program + "$$) p(x, y)";
        CHECK(rows(*db, "SELECT count(*) FROM " + in) != "0");
        CHECK(same(*db, "SELECT * FROM " + in + " ORDER BY p"));
        for (const char* c: {"x = 5", "x = 6", "y::text = '3'", "x = 7 AND y::text = '1'", "x > 20"}) CHECK(same(*db, "SELECT * FROM " + in + " WHERE " + c + " ORDER BY p"));
        CHECK(same(*db, "SELECT q.v, p.y FROM q LEFT JOIN " + in + " ON p.x = q.v ORDER BY 1, 2"));
        CHECK(same(*db, "SELECT v, (SELECT count(*) || ' ' || max(y) FROM " + in + " WHERE p.x = q.v) FROM q ORDER BY 1, 2"));
    }
    CHECK(plan(*db, of(programs[3], "WHERE a = 5")).contains("asked by a"));

    // A number for each row, those of a program from 0, and the same ones for all who read them.
    const std::string numbered = ".decl r(a: number, i: number, j: number) r(a, i, i * 2) :- t(a: a), i = autoinc(). .output r";
    const std::string counts = "count(*), count(DISTINCT i), min(i), max(i), bool_and(j = i * 2)";
    CHECK(rows(*db, "SELECT " + counts + " FROM (DATALOG $$" + numbered + "$$) r") == "24,24,0,23,t");
    CHECK(rows(*db, "SELECT min(r.i), max(r.i), min(s.i), max(s.i) FROM (DATALOG $$" + numbered + "$$) r, (DATALOG $$" + numbered + "$$) s") == "0,23,0,23");
    CHECK(rows(*db, "SELECT count(DISTINCT (SELECT i FROM (DATALOG $$" + numbered + "$$) r WHERE r.a = t.a)) FROM t") == "24");
    CHECK(rows(*db, "SELECT count(*) FROM (DATALOG $$.decl r(a: number, i: number) r(a, autoinc()) :- t(a: a). .decl s(a: number, b: number) s(a, b) :- r(a, i), r(b, i). .output s$$) s") == "24");
    // (For each row of what the rule reads, and not one for all.)
    CHECK(rows(*db, "SELECT count(*), max(i) FROM (DATALOG $$.decl r(b: number, i: number) r(b, autoinc()) :- t(b: b), t(a: b). .output r$$) r") == "18,17");
    CHECK(rows(*db, "SELECT count(*) FROM (DATALOG $$.decl n(a: number) n(1). n(a + 1) :- n(a), a < 9. .decl r(a: number, i: number) r(a, autoinc()) :- n(a). r(a, i) :- r(a, i), i > 99. .output r$$) r") == "9");

    // One value, however often the rule uses it; one counter of a program; a number for each pair of two tables.
    CHECK(rows(*db, "SELECT count(*), count(DISTINCT x), bool_and(x = y) FROM (DATALOG $$.decl r(a: number, x: number, y: number) r(a, x, x) :- t(a: a), x = autoinc() + 1. .output r$$) r") == "24,24,t");
    CHECK(rows(*db, "SELECT count(*), count(DISTINCT i), max(i) FROM (DATALOG $$.decl r(a: number, i: number) r(a, autoinc()) :- t(a: a). r(-a, autoinc()) :- t(a: a). .output r$$) r") == "48,48,47");
    CHECK(rows(*db, "SELECT count(*), count(DISTINCT i), max(i) FROM (DATALOG $$.decl r(a: number, b: number, i: number) r(a, b, i) :- t(a: a), t(a: b), i = autoinc(). .output r$$) r") == "576,576,575");
    // (A relation of the catalog is read after what needs nothing.)
    CHECK(rows(*db, "SELECT count(*) > 3, count(*) = count(DISTINCT i) FROM (DATALOG $$.decl r(n: number, i: number) r(n, i) :- pg_type(typlen: n), i = autoinc(). .output r$$) r") == "t,t");
    CHECK(rows(*db, "SELECT count(*), max(x), min(x), sum(x) = (SELECT sum(100 / g) FROM generate_series(1, 23) g) FROM (DATALOG $$.decl r(a: number, x: number) r(a, 100 / autoinc()) :- t(a: a). .output r$$) r") == "23,100,4,t");
    CHECK(rows(*db, of("r(n) :- n = count : { t(a: a), !t(a: 100 / autoinc()) }.")) == rows(*db, "SELECT count(*) FROM generate_series(1, 23) g WHERE 100 / g > 24"));
    for (const char* q: {"r(range(1, 3)) :- t(a: _).", "r(a) :- t(a: a), a < range(1, 3).", "r(a) :- t(a: a), t(a: range(1, 3))."}) {
        CHECK(rows(*db, of(q)) == "42601: range(...) gives several values: it is allowed only as `X = range(...)`");
    }

    // A choice: a row for each key that there is, one that the rules give.
    const auto chosen = [&](const std::string& program, const std::string& check) {
        const std::string q = "SELECT " + check + " FROM (DATALOG $$" + program + "$$) c(x, y)";
        INFO(q);
        CHECK(a_query(*db, q));
        const std::string by_query = rows(*db, q);
        ByEngine e;
        return std::pair(by_query, rows(*db, q + " -- by the engine"));
    };
    const auto both = [&](const std::string& program, const std::string& check, const std::string& is) {
        const auto [now, then] = chosen(program, check);
        CHECK(now == is);
        CHECK(then == is);
    };
    const std::string given = ", bool_and(EXISTS (SELECT FROM t WHERE t.a = x AND t.b = y))";
    both(".decl c(a: number, b: number) choice-domain b c(a, b) :- t(a: a, b: b). .output c", "count(*), count(DISTINCT y)" + given, "4,4,t");
    // A key of two columns.
    both(".decl c(a: number, b: number, k: number) choice-domain (b, k) c(a, b, k) :- t(a: a, b: b), k = a % 3. .decl d(a: number, b: number) d(a, b) :- c(a, b, _). .output d", "count(*), count(DISTINCT (y, x % 3))" + given, "12,12,t");
    // Two keys: pairs of a's and b's, each in one.
    both(".decl c(a: number, b: number) choice-domain a, b c(a, b) :- t(a: a, b: b). .output c", "count(DISTINCT x) = count(*), count(DISTINCT y)" + given, "t,4,t");
    // A row that another one's key keeps out takes none itself.
    both(".decl f(a: number, b: number) f(1, 1). f(3, 1). f(3, 5). f(1, 7). f(4, 7). .decl c(a: number, b: number) choice-domain a, b c(a, b) :- f(a, b). .output c",
         "string_agg(x || ' ' || y, ', ' ORDER BY x)", "1 1, 3 5, 4 7");
    // A tree that reaches all: each node has one parent, and the recursion reads what was chosen.
    exec(*db, "CREATE TABLE e(a int NOT NULL, b int NOT NULL); INSERT INTO e SELECT a, b FROM generate_series(1, 12) a, generate_series(1, 12) b WHERE a <> b AND (a + b) % 3 > 0");
    const std::string tree = ".decl c(a: number, b: number) choice-domain b c(0, 1). c(a, b) :- c(_, a), e(a: a, b: b), b != 1. .output c";
    both(tree, "count(*), count(DISTINCT y), bool_and(x = 0 OR EXISTS (SELECT FROM e WHERE e.a = x AND e.b = y))", "12,12,t");
    // One who knows a key's value has the row that was chosen of all.
    const std::string one = ".decl c(a: number, b: number) choice-domain b c(a, b) :- t(a: a, b: b). .output c";
    CHECK(rows(*db, of(one, "WHERE b = 2")) == rows(*db, "SELECT * FROM (SELECT * FROM (DATALOG $$" + one + "$$) c OFFSET 0) c WHERE b = 2"));
    CHECK(rows(*db, "SELECT count(*) FROM t JOIN (DATALOG $$" + one + "$$) c ON c.b = t.b AND c.a = t.a") == "4");
    CHECK(!plan(*db, of(tree, "WHERE b = 2")).contains("asked by"));
    CHECK(plan(*db, of(one)).contains("Rows once (c by choice)"));
}

// The rows of a recursion's relation by values: none has the value NULL of a reader.
TEST_CASE("program query: a relation is not read by NULL", "[sql][program-query]")
{
    const SqlType number{TypeId::int8};
    Value none;
    none.type = TypeId::int8;
    none.null = true;
    Value five = none;
    five.null = false;
    five.i = 5;
    Relation rel(std::vector{number, number});
    REQUIRE(rel.insert(Row{none, five}));
    REQUIRE(rel.insert(Row{five, none}));
    rel.hi = rel.size();
    const auto found = [&](const Value& key) {
        auto by = std::make_shared<BExpr>();
        by->kind = BK::constant;
        by->type = number;
        by->val = key;
        Plan p;
        p.kind = PK::relation;
        p.rel = &rel;
        p.types = {number, number};
        p.bind_cols = {0};
        p.exprs = {by};
        TextPool pool;
        const std::vector<Value> params;
        Ctx ctx{nullptr, pool, params, {}, {}, {}};
        int n = 0;
        REQUIRE(run(p, ctx, [&](RowRef) -> Expected<bool> { n++; return true; }));
        return n;
    };
    CHECK(found(five) == 1);
    CHECK(found(none) == 0);
}

// What nobody reads of an atom is not multiplied: one match is enough (as_a_set). Of SQL's DISTINCT and UNION as well.
TEST_CASE("program query: one match is enough where rows are a set", "[sql][program-query]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE n(x int NOT NULL)");
    exec(*db, "INSERT INTO n SELECT g % 400 FROM generate_series(1, 2000) g");
    exec(*db, "CREATE TABLE i(a int NOT NULL, b int, c int)");                 // 40 rows of each a
    exec(*db, "INSERT INTO i SELECT g % 50, CASE WHEN g % 3 > 0 THEN g END, g % 2 FROM generate_series(0, 1999) g");
    exec(*db, "CREATE INDEX ON i(a)");
    exec(*db, "CREATE TABLE l(a int PRIMARY KEY, b int)");                    // large beside the others
    exec(*db, "INSERT INTO l SELECT g, g % 100 FROM generate_series(1, 20000) g");
    exec(*db, "CREATE TABLE few(x int NOT NULL)");
    exec(*db, "INSERT INTO few VALUES (1), (3), (3), (7), (500)");

    // By the whole of it: 2000^6 rows.
    const std::string cross = of("q(1) :- n(x: _), n(x: _), i(a: _), i(a: _, b: 7), l(a: _), l(b: 5).");
    CHECK(same(*db, cross));
    CHECK(plan(*db, cross).contains("(first match)"));
    const std::string once = of(".decl no(x: number) q(1) :- n(x: _), n(x: _), i(a: _), i(a: _, b: 7), l(a: _), l(b: 5), !no(_).");
    CHECK(plan(*db, once).contains("One-Time Filter"));
    CHECK(same(*db, once));
    CHECK(same(*db, of("q(x) :- n(x: x), n(x: _), i(a: _), i(a: y, b: z), l(a: y, b: w), n(x: w), x < 9.", "ORDER BY p")));
    CHECK(same(*db, of("q(x) :- few(x: x), i(a: x), i(a: x, c: 1), i(a: x, b: b), i(a: x, c: c), b > c.", "ORDER BY p")));
    CHECK(same(*db, of("q(x) :- few(x: x), i(a: x), i(a: x), i(a: x), i(a: x), i(a: x).", "ORDER BY p")));
    CHECK(same(*db, of("q(x) :- few(x: x), !l(a: x, b: 4), l(a: _, b: 500).", "ORDER BY p")));
    CHECK(same(*db, of("p(x) :- few(x: x). p(y) :- p(x), y = x + 1, y < 30, n(x: _), i(a: x), i(a: y), i(a: y), l(b: _), l(b: _).", "ORDER BY p")));
    CHECK(same(*db, of("p(x, y) :- few(x: x), y = x + 1. p(x, z) :- p(x, y), p(y, _), p(_, w), p(w, _), z = (y * 3) % 40, i(a: z).", "ORDER BY p")));

    // A SELECT's rows in two ways: a set, and the groups of all rows.
    const auto both = [&](const std::string& cols, const std::string& from) {
        INFO("SELECT DISTINCT " + cols + " FROM " + from);
        INFO(plan(*db, "SELECT DISTINCT " + cols + " FROM " + from));
        const std::string set = rows(*db, "SELECT DISTINCT " + cols + " FROM " + from + " ORDER BY " + cols);
        CHECK(!set.starts_with("42"));
        CHECK(set == rows(*db, "SELECT " + cols + " FROM " + from + " GROUP BY " + cols + " ORDER BY " + cols));
        CHECK(set == rows(*db, "SELECT * FROM (SELECT " + cols + " FROM " + from + " UNION SELECT " + cols + " FROM " + from + ") q ORDER BY q"));
    };
    both("few.x", "few JOIN i ON i.a = few.x");
    both("few.x", "few JOIN i ON i.a = few.x AND i.b > few.x + 100");
    both("few.x", "few JOIN n ON n.x = few.x");
    both("few.x", "few JOIN n ON n.x > few.x");
    both("few.x", "few LEFT JOIN n ON n.x = few.x");
    both("few.x", "few LEFT JOIN i ON i.a = few.x AND i.c = 1");
    both("i.c", "few LEFT JOIN i ON i.a = few.x AND i.c = 1");
    both("few.x", "few, LATERAL (SELECT a FROM l WHERE l.b = few.x ORDER BY a LIMIT 3) q");
    both("few.x", "few, LATERAL (SELECT a FROM l WHERE l.b = few.x ORDER BY a LIMIT 3) q WHERE q.a > few.x + 100");
    both("few.x", "few RIGHT JOIN i ON i.a = few.x");
    both("few.x, i.c", "few FULL JOIN i ON i.a = few.x");
    both("l.b", "few JOIN l ON l.a = few.x JOIN i ON i.a = few.x");
    both("few.x", "few RIGHT JOIN (SELECT * FROM i WHERE a = 3) i ON i.a = few.x");
    both("few.x", "(SELECT * FROM few WHERE x < 2) few FULL JOIN (SELECT * FROM i WHERE a = 1) i ON i.a = few.x");
    exec(*db, "CREATE TABLE z(x int, y int)");                                // no index
    exec(*db, "INSERT INTO z SELECT g % 10, g FROM generate_series(1, 300) g");
    both("few.x", "few JOIN z ON z.x = few.x AND z.y > few.x + 250");
    both("few.x", "few JOIN z ON z.y > few.x + 290");
    both("few.x", "few JOIN l ON l.a = few.x JOIN i ON i.a = l.b AND i.c = 1");
    both("few.x", "few JOIN l ON l.a = few.x JOIN i ON i.a IN (l.b, l.b + 1) AND i.c = 1");
    both("few.x", "few JOIN l ON l.a = few.x JOIN l m ON m.a > l.b AND m.a < l.b + 3");
    // Of an EXCEPT or an INTERSECT each row counts as a whole.
    both("q.x", "(SELECT few.x, z.y FROM few JOIN z ON z.x = few.x EXCEPT SELECT x, y FROM z WHERE y < 20) q");
    both("q.x", "(SELECT few.x, z.y FROM few JOIN z ON z.x = few.x INTERSECT SELECT x, y FROM z WHERE y > 280) q");
    both("q.x", "(SELECT few.x, z.y FROM few JOIN z ON z.x = few.x UNION SELECT x, y FROM z WHERE y > 298) q");
    CHECK(plan(*db, "SELECT DISTINCT few.x FROM few JOIN i ON i.a = few.x").contains("(first match)"));
    CHECK(!plan(*db, "SELECT DISTINCT i.b FROM few JOIN i ON i.a = few.x").contains("(first match)"));
    CHECK(!plan(*db, "SELECT few.x FROM few JOIN i ON i.a = few.x").contains("(first match)"));
    CHECK(!plan(*db, "SELECT few.x FROM few JOIN i ON i.a = few.x UNION ALL SELECT 1").contains("(first match)"));
    CHECK(plan(*db, "SELECT DISTINCT few.x FROM few RIGHT JOIN i ON i.a = few.x AND i.b = few.x + 1").contains("Right"));
    // Whether there is a row an index says by itself, when that is all of the condition.
    exec(*db, "CREATE TABLE t(a int, s text, m numeric, d date)");
    exec(*db, "INSERT INTO t SELECT g % 20, CASE WHEN g % 4 > 0 THEN 's' || g % 9 END, g % 5, date '2026-01-01' + g % 30 FROM generate_series(1, 5000) g");
    for (const char* c: {"a, s", "s", "m", "d"}) exec(*db, std::string("CREATE INDEX ON t(") + c + ")");
    exec(*db, "CREATE TABLE v(x bigint, s text, m numeric, d date)");
    exec(*db, "INSERT INTO v VALUES (1, 's1', 1.00, '2026-01-03'), (2, 's22', 7, '2025-01-01'), (5000000000, NULL, 0, NULL), (NULL, 's3', NULL, '2026-01-04'), (19, 's4', 4, '2026-01-30')");
    const auto by_index = [&](const std::string& cond) {
        both("v.x", "v JOIN t ON " + cond);
        return plan(*db, "SELECT DISTINCT v.x FROM v JOIN t ON " + cond).contains("Index Only Scan");
    };
    CHECK(by_index("t.a = v.x"));
    CHECK(by_index("t.a = v.x AND t.s = v.s"));
    CHECK(by_index("t.a = v.x AND t.s = 's' || v.x"));
    CHECK(by_index("v.s = t.s"));
    CHECK(by_index("t.d = v.d"));
    CHECK(!by_index("t.m = v.m"));                         // 1 and 1.00 are two texts of one value
    CHECK(!by_index("t.a = v.x AND t.d > v.d"));
    CHECK(!by_index("t.a = v.x AND t.a = length(v.s)"));
    CHECK(!by_index("t.a = v.x AND t.a <> v.x"));
    CHECK(!by_index("t.a > v.x AND t.a < v.x + 3"));
    CHECK(!by_index("t.a IN (v.x, v.x + 1)"));
    CHECK(!by_index("t.a = v.x AND t.s > v.s"));
    CHECK(!by_index("t.a = v.x AND t.m = v.m"));
    both("v.x", "v LEFT JOIN t ON t.a = v.x");
    CHECK(plan(*db, "SELECT DISTINCT v.x FROM v LEFT JOIN t ON t.a = v.x").contains("Index Only Scan"));
    both("t.s", "v JOIN t ON t.a = v.x");
    CHECK(rows(*db, "SELECT DISTINCT 1 FROM v JOIN t ON t.a = v.x") == "1");
    // Nothing of the rows is read: the first one is enough.
    CHECK(plan(*db, "SELECT DISTINCT 1 FROM l").contains("Limit"));
    CHECK(rows(*db, "SELECT DISTINCT 1 FROM l") == "1");
    CHECK(rows(*db, "SELECT DISTINCT 1 FROM l WHERE a < 0") == "");
    CHECK(rows(*db, "SELECT 1 FROM l UNION SELECT 2 FROM few, l") == "1 2");
    // What may differ from one time to another is computed for each row.
    CHECK(!plan(*db, "SELECT DISTINCT few.x + 0 * random() FROM few JOIN i ON i.a = few.x").contains("(first match)"));
    CHECK(!plan(*db, "SELECT DISTINCT few.x FROM few JOIN i ON i.a = few.x AND random() > i.b").contains("(first match)"));
    // A function that writes is called for each row, though nobody reads what it gives.
    exec(*db, "CREATE TABLE calls(i int); CREATE FUNCTION noted(i int) RETURNS int LANGUAGE plpgsql AS $$ BEGIN INSERT INTO calls VALUES (i); RETURN i; END $$");
    for (const char* q: {"SELECT DISTINCT 1 FROM (SELECT noted(i) FROM generate_series(1, 10) i) x",
                         "SELECT DISTINCT g FROM generate_series(1, 2) g, LATERAL (SELECT noted(i + g) FROM generate_series(1, 5) i) x",
                         "SELECT DISTINCT g FROM generate_series(1, 2) g LEFT JOIN LATERAL (SELECT noted(i + g) FROM generate_series(1, 5) i) x ON true",
                         "SELECT g FROM generate_series(1, 2) g, LATERAL (SELECT noted(i + g) FROM generate_series(1, 5) i) x UNION SELECT 7"}) {
        INFO(q);
        exec(*db, "TRUNCATE calls");
        exec(*db, q);
        CHECK(rows(*db, "SELECT count(*) FROM calls") == "10");
    }
    CHECK(!plan(*db, "SELECT DISTINCT few.x FROM few LEFT JOIN i ON i.a = few.x WHERE random() > 0.5").contains("(first match)"));
    // Larger than work_mem.
    exec(*db, "SET work_mem = '64kB'");
    both("n.x", "n JOIN l ON l.b > n.x");
    both("n.x", "n JOIN l ON l.b = n.x");
    both("n.x", "n JOIN l ON l.b * 4 + 3 >= n.x");         // one after another they have a match
    // (Each match of each: 10^12 rows.)
    CHECK(rows(*db, "SELECT count(*) FROM (SELECT DISTINCT n.x FROM n JOIN l ON l.b >= n.x % 3 JOIN l m ON m.b >= n.x % 3) q") == "400");
}

// A table that is larger than work_mem and has no index is read in each round and for each outer row: it is written once and its rows
// are found (run_join_apart).
TEST_CASE("program query: a join's side larger than work_mem, run again and again", "[sql][program-query]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE e(a int, b int, t text)");          // 200 chains of 50, NULLs, and equal rows
    exec(*db, "INSERT INTO e SELECT g, CASE WHEN g % 50 < 49 THEN g + 1 END, 'a row of some length ' || g % 3 FROM generate_series(0, 9999) g");
    exec(*db, "INSERT INTO e SELECT CASE WHEN g % 2 = 0 THEN g END, g + 2, NULL FROM generate_series(100, 140) g");
    exec(*db, "CREATE TABLE s(k int NOT NULL, v int)");
    exec(*db, "INSERT INTO s SELECT g, CASE WHEN g % 5 > 0 THEN 97 + g * 3 END FROM generate_series(1, 40) g");

    const char* const queries[] = {
        "SELECT * FROM (DATALOG $$p(100). p(y) :- p(x), e(a: x, b: y).$$) p ORDER BY p",
        "SELECT * FROM (DATALOG $$p(100, \"\"). p(y, t) :- p(x, _), e(a: x, b: y, t: t), y != 120.$$) p ORDER BY p",
        "SELECT * FROM (DATALOG $$p(149). p(x) :- p(y), e(a: x, b: y - 1 + 1).$$) p ORDER BY p",
        "SELECT * FROM (DATALOG $$p(100). p(y) :- p(x), e(a: z, b: y), z + 1 = x + 1.$$) p ORDER BY p",
        "SELECT * FROM (DATALOG $$p(100). p(300). p(700). p(x + 1) :- p(x), e(a: x), x < 720.$$) p ORDER BY p",
        "SELECT k, (SELECT count(*) || ' ' || count(i.k) FROM (SELECT * FROM s WHERE k > 38) i RIGHT JOIN e ON e.a = i.v AND i.k > s.k) FROM s WHERE k > 36 ORDER BY 1",
        "WITH RECURSIVE w(x) AS (SELECT 100 UNION SELECT e.b FROM w JOIN e ON e.a = w.x) SELECT * FROM w ORDER BY 1",
        "WITH RECURSIVE w(x, n) AS (SELECT 100, 0 UNION SELECT e.b, n + 1 FROM w LEFT JOIN e ON e.a = w.x AND e.b < 130 WHERE n < 40) SELECT * FROM w ORDER BY 1, 2",
        "SELECT k, (SELECT count(*) || ' ' || count(e.a) || ' ' || coalesce(sum(e.b), 0) FROM s i LEFT JOIN e ON e.a = i.v WHERE i.k % 7 = s.k % 7) FROM s ORDER BY 1",
        "SELECT k, (SELECT count(*) || ' ' || sum(e.b) FROM s i JOIN e ON e.a = i.v AND e.b > i.k + 110 WHERE i.k > s.k) FROM s ORDER BY 1",
        "SELECT k, EXISTS (SELECT FROM s i JOIN e ON e.a = i.v WHERE i.k > s.k) FROM s ORDER BY 1",
    };
    std::vector<std::string> then;
    for (const char* q: queries) then.push_back(rows(*db, q));
    exec(*db, "SET work_mem = '64kB'");
    for (size_t i = 0; i < std::size(queries); i++) {
        INFO(queries[i]);
        INFO(plan(*db, queries[i]));
        CHECK(!then[i].starts_with("42"));
        CHECK(rows(*db, queries[i]) == then[i]);
        // A statement that is run again begins anew.
        auto st = db->prepare(queries[i]);
        REQUIRE(st);
        for (int run = 0; run < 2; run++) {
            CHECK(rows(*st) == then[i]);
            st->reset();
        }
    }
}

TEST_CASE("program query: Q1, random programs", "[sql][program-query]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(a int PRIMARY KEY, b int, c text NOT NULL)");
    exec(*db, "CREATE TABLE s(a int NOT NULL, b bigint NOT NULL, c varchar(9))");
    exec(*db, "CREATE TABLE p(a int, b int NOT NULL, c text NOT NULL, PRIMARY KEY (a, c))");
    exec(*db, "INSERT INTO t SELECT g, CASE WHEN g % 4 = 0 THEN NULL ELSE g % 6 END, chr(97 + g % 5) FROM generate_series(0, 19) g");
    exec(*db, "INSERT INTO s SELECT g % 6, g % 4, CASE WHEN g % 5 = 1 THEN NULL ELSE chr(97 + g % 4) END FROM generate_series(0, 40) g");
    exec(*db, "INSERT INTO p SELECT g / 3, g % 5, chr(97 + g % 3) FROM generate_series(0, 24) g");
    exec(*db, "CREATE INDEX ON t(b)");
    exec(*db, "CREATE INDEX ON s(a, b)");
    exec(*db, "CREATE TABLE z(a int, b bigint, c text)");          // nothing tells its rows apart but all of them
    exec(*db, "INSERT INTO z SELECT CASE WHEN g % 3 > 0 THEN g % 7 END, CASE WHEN g % 5 > 1 THEN g % 4 END, CASE WHEN g % 2 > 0 THEN chr(97 + g % 4) END FROM generate_series(0, 50) g");
    exec(*db, "CREATE INDEX ON z(a)");

    const char* const given = std::getenv("MEMORIA_TEST_SEED");
    std::mt19937 rnd(given ? unsigned(std::atoi(given)) : 20261231);
    const auto die = [&](int n) { return int(rnd() % unsigned(n)); };
    const auto pick = [&](const std::vector<std::string>& v) { return v[size_t(die(int(v.size())))]; };
    int queries = 0, rows_seen = 0, refused = 0, recursive = 0, asked = 0;
    const int Programs = 1200;
    for (int k = 0; k < Programs; k++) {
        std::vector<std::string> unread;             // relations, all r(number, symbol); some of them read already
        std::string program;
        const int relations = 1 + die(4);
        for (int rel = 0; rel < relations; rel++) {
            const std::string name = std::format("q{}", rel);
            // Some read themselves, and some the next one, which may read them.
            const bool turns = die(3) == 0;
            const int rules = 1 + turns + (die(3) == 0) + (die(5) == 0);
            for (int i = 0; i < rules; i++) {
                int fresh = 0;
                const bool step = turns && i > 0 && die(4);
                // A body's text; `ns`, `ss`: the numbers and the strings bound.
                auto body = [&](auto& self, std::vector<std::string>& ns, std::vector<std::string>& ss, int depth) -> std::string {
                    std::vector<std::string> ls;
                    const int atoms = 1 + die(depth ? 2 : 3);
                    const auto num = [&]() -> std::string {
                        if (!ns.empty() && die(3)) return pick(ns);
                        if (die(4) == 0) return std::to_string(die(7));
                        return ns.emplace_back(std::format("x{}", fresh++));
                    };
                    const auto text = [&]() -> std::string {
                        if (!ss.empty() && die(3) == 0) return pick(ss);
                        if (die(5) == 0) return std::format("\"{}\"", char('a' + die(5)));
                        return ss.emplace_back(std::format("y{}", fresh++));
                    };
                    for (int a = step && !depth ? 1 + die(2) : 0; a > 0; a--) {
                        const std::string q = rel + 1 < relations && die(4) == 0 ? std::format("q{}", rel + 1) : name;
                        const std::string n = die(5) ? num() : "_", s = die(3) ? text() : "_";
                        ls.push_back(std::format("{}({}, {})", q, n, s));
                    }
                    for (int a = step && !depth ? die(2) : atoms; a > 0; a--) {
                        if (!unread.empty() && die(2)) {
                            const size_t at = size_t(die(int(unread.size())));
                            const std::string q = unread[at];
                            if (die(2)) unread.erase(unread.begin() + ptrdiff_t(at));
                            const std::string n = die(5) ? num() : "_", s = die(3) ? text() : "_";
                            ls.push_back(std::format("{}({}, {})", q, n, s));
                            continue;
                        }
                        std::string args;
                        const auto arg = [&](const char* c, const std::string& v) { args += (args.empty() ? "" : ", ") + std::string(c) + ": " + v; };
                        if (die(3)) arg("a", num());
                        if (die(3) == 0) arg("b", num());
                        if (die(2) || args.empty()) arg("c", text());
                        ls.push_back(std::format("{}({})", pick({"t", "s", "p", "z"}), args));
                    }
                    const auto bound_n = [&] { return ns.empty() || die(4) == 0 ? std::to_string(die(7)) : pick(ns); };
                    const auto expr = [&] {
                        switch (die(5)) {
                            case 0: return bound_n() + " + " + bound_n();
                            case 1: return bound_n() + " * " + bound_n() + " - " + bound_n();
                            case 2: return std::format("({} / {})", bound_n(), bound_n());
                            case 3: return std::format("min({}, {})", bound_n(), bound_n());
                            default: return bound_n();
                        }
                    };
                    for (int c = die(3); c > 0; c--) {
                        switch (die(7)) {
                            case 0: ls.push_back(expr() + " " + pick({"<", "<=", "!=", ">", "="}) + " " + expr()); break;
                            case 1:
                                if (!ss.empty()) ls.push_back(pick(ss) + " " + pick({"<", "!=", ">="}) + std::format(" \"{}\"", char('a' + die(5))));
                                break;
                            case 2: {
                                const std::string v = std::format("x{}", fresh++);
                                ls.push_back(v + " = " + expr());
                                ns.push_back(v);
                                break;
                            }
                            case 3:
                            case 4: {
                                if (!unread.empty() && die(2)) {
                                    ls.push_back(std::format("!{}({}, {})", pick(unread), expr(), ss.empty() || die(2) ? "_" : pick(ss)));
                                    break;
                                }
                                const std::string t = pick({"t", "s", "p", "z"});
                                ls.push_back(std::format("!{}(a: {}{})", t, expr(), die(2) || ss.empty() ? "" : ", c: " + pick(ss)));
                                break;
                            }
                            case 5: {
                                if (depth) break;
                                std::vector<std::string> in = ns, is = ss;
                                const std::string inner = self(self, in, is, depth + 1);
                                // The result may have the name of what is within.
                                const std::string v = die(3) || in.empty() || std::ranges::contains(ns, in.back()) ? std::format("x{}", fresh++) : in.back();
                                const std::string arg = in.empty() ? "1" : die(2) ? in.back() : pick(in) + " + " + in.back();
                                const std::string fn = pick({"count", "sum", "min", "max", "mean"});
                                // The names made within are not seen without.
                                ls.push_back(fn == "count" ? std::format("{} = count : {{ {} }}", v, inner)
                                             : fn == "mean" ? std::format("{} = to_number(mean to_float({}) * 1000.0 : {{ {} }})", v, arg, inner)
                                                            : std::format("{} = {} {} : {{ {} }}", v, fn, arg, inner));
                                ns.push_back(v);
                                break;
                            }
                            case 6: {
                                const std::string v = std::format("x{}", fresh++);
                                ls.push_back(std::format("{} = range({}, {})", v, bound_n(), die(5)));
                                ns.push_back(v);
                                break;
                            }
                        }
                    }
                    std::shuffle(ls.begin(), ls.end(), rnd);
                    std::string r;
                    for (const auto& l: ls) r += (r.empty() ? "" : ", ") + l;
                    return r;
                };
                std::vector<std::string> ns, ss;
                std::string b = body(body, ns, ss, 0);
                const std::string head = ns.empty() ? "1" : pick(ns);
                if (turns || rel > 0) b += std::format(", {0} < 12, {0} > -12", head);        // its numbers come to an end
                program += std::format("{}({}, {}) :- {}. ", name, head, ss.empty() ? "\"z\"" : pick(ss), b);
            }
            unread.push_back(name);
        }
        program += std::format(".output q{}", relations - 1);
        const std::string q = std::format("SELECT * FROM (DATALOG $${}$$) o(n, w) {} ORDER BY n, w", program,
                                          die(2) ? "" : die(2) ? std::format("WHERE n = {}", die(5)) : die(2) ? std::format("WHERE n > {} AND w = '{}'", die(3), char('a' + die(4)))
                                                 : die(2) ? std::format("WHERE n < {} AND w >= '{}'", die(6), char('a' + die(4))) : std::format("WHERE n IN ({}, {})", die(5), die(5)));
        const std::string r = rows(*db, q);
        // A name that is within an aggregate and without, bound too late.
        // Or a relation that is absent, or counted, in a recursion with its reader.
        if (r.starts_with("42P10:") || r.starts_with("42P19:")) {
            refused++;
            ByEngine e;
            CHECK(rows(*db, q + " -- by the engine").substr(0, 5) == r.substr(0, 5));
            continue;
        }
        if (r.size() > 6 && r[5] == ':') {
            INFO(q);
            CHECK(r.substr(0, 5) == "");          // the programs are made right
            continue;
        }
        rows_seen += !r.empty();
        queries += same(*db, q);
        if (!plan(*db, q).contains("Recursion (")) continue;
        recursive++;
        // Questions: one, several that add up, of both columns.
        const std::string in = std::format("(DATALOG $${}$$) o(n, w)", program);
        const std::string few = std::format("(VALUES ({}, 'a'), ({}, 'z'), (NULL, 'b'), ({}, 'c')) v(a, b)", die(6), die(6) - 2, die(12));
        for (const std::string& x: {std::format("SELECT * FROM {} WHERE {} ORDER BY n, w", in, die(2) ? std::format("n = {}", die(6)) : std::format("w = '{}'", char('a' + die(4)))),
                                    std::format("SELECT * FROM {} JOIN {} ON {} ORDER BY 1, 2, 3, 4", few, in, die(2) ? "n = a" : die(2) ? "w = b" : "n = a AND w = b"),
                                    std::format("SELECT a, (SELECT count(*) || ' ' || coalesce(max(w), '') FROM {} WHERE {}) FROM {} ORDER BY 1, 2", in, die(2) ? "n = a" : "w = b", few)}) {
            CHECK(same(*db, x));
            asked += plan(*db, x).contains("asked by");
        }
    }
    CHECK(refused < Programs / 5);
    CHECK(queries == Programs - refused);
    CHECK(rows_seen > Programs / 3);
    CHECK(recursive > Programs / 8);
    CHECK(asked > recursive / 2);
}
