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

// What grew faster than its data (series 14, R10): a PL/pgSQL array changed element by element, a moving window's frame,
// a long chain of ANDs or ORs. Each has a quicker way now; the laws here say that it gives what the plain way gives.

#include <memoria/sql/database.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <format>
#include <optional>
#include <random>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::sql;

namespace {

Database memory()
{
    auto db = Database::open();
    REQUIRE(db);
    return std::move(*db);
}

void exec(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    if (!r) FAIL(std::string(text.substr(0, 2000)) + ": " + sql_message(r.error()));
}

// The first row's first value, "-" of a NULL; an error's SQLSTATE.
std::string one(Database& db, std::string_view sql)
{
    auto st = db.prepare(sql);
    if (!st) return "error " + std::string(sqlstate(st.error()));
    auto r = st->step();
    if (!r) return "error " + std::string(sqlstate(r.error()));
    if (!*r) return "none";
    auto t = format(st->column(0));
    return t ? std::string(*t) : std::string("-");
}

// A variable's array as it should be: its lower bound and its elements, written as in a literal.
struct Model {
    int64_t lb = 1;
    std::vector<std::string> items;

    void append(std::string x) { items.push_back(std::move(x)); }
    void set(int64_t i, std::string x)
    {
        if (items.empty()) {
            lb = i;
            items.push_back(std::move(x));
            return;
        }
        while (i < lb) {
            items.insert(items.begin(), "NULL");
            lb--;
        }
        while (i >= lb + int64_t(items.size())) items.push_back("NULL");
        items[size_t(i - lb)] = std::move(x);
    }
    std::string literal() const
    {
        std::string s = items.empty() || lb == 1 ? "" : std::format("[{}:{}]=", lb, lb + int64_t(items.size()) - 1);
        s += "{";
        for (size_t i = 0; i < items.size(); i++) s += (i ? "," : "") + items[i];
        return s + "}";
    }
};

}

TEST_CASE("sql sizes: an array of PL/pgSQL changed in place is the array made anew", "[sql][sizes]")
{
    auto db = memory();
    struct Kind {
        std::string type;
        std::vector<std::string> values;   // as in an array's literal
    };
    const std::vector<Kind> kinds{
        {"int", {"0", "-7", "2147483647", "NULL"}},
        {"bigint", {"5", "-9000000000000000000", "NULL"}},
        {"text", {"a", "\"\"", "\"a longer text, with a comma\"", "NULL", "\"NULL\""}},
        {"numeric", {"1.50", "123456789012345678901234567890123456789012345.6789", "NaN", "-3", "NULL"}},
        {"boolean", {"t", "f", "NULL"}},
        {"float8", {"0.1", "-Infinity", "NaN", "NULL"}},
        {"interval", {"\"1 day\"", "01:02:03", "NULL"}},
        {"date", {"2026-12-27", "infinity", "NULL"}},
        {"varchar(3)", {"abc", "x", "NULL"}},
    };
    std::mt19937 rng(14);
    auto below = [&](size_t n) { return size_t(rng() % n); };
    for (int round = 0; round < 270; round++) {
        const Kind& k = kinds[size_t(round) % kinds.size()];
        const std::string elem = k.type;
        Model a;
        std::string body;
        auto value = [&](const std::string& x) {
            if (x == "NULL") return std::string("NULL::") + elem;
            std::string t = x.front() == '"' ? x.substr(1, x.size() - 2) : x;
            return "'" + t + "'::" + elem;
        };
        const size_t steps = 1 + below(24);
        for (size_t s = 0; s < steps; s++) {
            const std::string& x = k.values[below(k.values.size())];
            switch (below(6)) {
                case 0: case 1:
                    a.append(x);
                    body += std::format("a := a || {};\n", value(x));
                    break;
                case 2: {
                    const int64_t i = a.items.empty() ? int64_t(below(5)) - 1 : a.lb + int64_t(below(a.items.size() + 3)) - 1;
                    a.set(i, x);
                    body += std::format("a[{}] := {};\n", i, value(x));
                    break;
                }
                case 3: {
                    if (a.items.empty()) break;
                    // An element of the array itself, whose bytes move.
                    const size_t i = below(a.items.size());
                    a.append(std::string(a.items[i]));
                    body += std::format("a := a || a[{}];\n", a.lb + int64_t(i));
                    break;
                }
                case 4: {
                    if (a.items.empty()) break;
                    const size_t i = below(a.items.size()), j = below(a.items.size() + 1);
                    a.set(a.lb + int64_t(j), std::string(a.items[i]));
                    body += std::format("a[{}] := a[{}];\n", a.lb + int64_t(j), a.lb + int64_t(i));
                    break;
                }
                case 5:
                    // Another holds the array as it was.
                    body += "b := a;\n";
                    if (below(2)) body += std::format("b := b || {};\n", value(x));
                    break;
            }
        }
        const bool start = below(3) == 0;
        exec(db, std::format("CREATE OR REPLACE FUNCTION f() RETURNS text LANGUAGE plpgsql AS $$ DECLARE a {}[]{}; b {}[]; BEGIN\n{} RETURN a::text; END $$",
                             elem, start ? " := '{}'" : "", elem, body));
        const std::string got = one(db, "SELECT f()");
        const std::string want = a.items.empty() ? (start ? "{}" : "-") : one(db, std::format("SELECT '{}'::{}[]::text", a.literal(), elem));
        INFO(elem << "\n" << body);
        CHECK(got == want);
    }
}

TEST_CASE("sql sizes: who else holds an array that a function changes", "[sql][sizes]")
{
    auto db = memory();
    auto f = [&](std::string_view decl, std::string_view body, std::string_view result = "a::text") {
        exec(db, std::format("CREATE OR REPLACE FUNCTION f(p int[] DEFAULT '{{1,2}}') RETURNS text LANGUAGE plpgsql AS $$ DECLARE {} BEGIN {} RETURN {}; END $$", decl, body, result));
        return one(db, "SELECT f()");
    };
    // A loop over the array goes over what it was.
    CHECK(f("a int[] := '{1,2,3}'; x int;", "FOREACH x IN ARRAY a LOOP a := a || x * 10; END LOOP;") == "{1,2,3,10,20,30}");
    CHECK(f("a int[] := '{1,2,3}'; x int;", "FOR x IN SELECT unnest(a) LOOP a := a || x * 10; a[1] := 7; END LOOP;") == "{7,2,3,10,20,30}");
    CHECK(f("a int[] := '{1,2,3}'; c refcursor; x int; s int := 0;",
            "OPEN c FOR SELECT unnest(a); LOOP FETCH c INTO x; EXIT WHEN NOT FOUND; a := a || x; a[2] := 0; s := s + x; END LOOP; CLOSE c;", "s || ' ' || a::text")
          == "6 {1,0,3,1,2,3}");
    // A copy is apart, both ways.
    CHECK(f("a int[] := '{1,2}'; b int[];", "a := a || 3; b := a; a[1] := 9; b := b || 4; a := a || 5;", "a::text || b::text") == "{9,2,3,5}{1,2,3,4}");
    // A parameter.
    CHECK(f("a int[];", "p := p || 3; a := p; p[1] := 0;", "a::text || p::text") == "{1,2,3}{0,2,3}");
    // What a failed statement left.
    CHECK(f("a int[] := '{1,2}';", "a := a || 3; BEGIN a := a || (1 / (a[1] - 1)); EXCEPTION WHEN division_by_zero THEN a := a || 4; END;") == "{1,2,3,4}");
    CHECK(f("a int[] := '{1,2}';", "BEGIN a := a || 3; a[1] := 5; RAISE EXCEPTION 'x'; EXCEPTION WHEN raise_exception THEN NULL; END;") == "{5,2,3}");
    // The variable's own rules.
    exec(db, "CREATE DOMAIN few AS int[] CHECK (cardinality(VALUE) < 3)");
    CHECK(f("a few := '{1}';", "a := a || 2;") == "{1,2}");
    CHECK(f("a few := '{1}';", "a := a || 2; a := a || 3;") == "error 23514");
    CHECK(f("a few := '{1}';", "a[2] := 2; a[3] := 3;") == "error 23514");
    // Two dimensions; an element of another type; a NULL array.
    CHECK(f("a int[] := '{{1,2},{3,4}}';", "a[2][1] := 9;") == "{{1,2},{9,4}}");
    CHECK(f("a int[] := '{{1,2},{3,4}}';", "a[1] := 9;") == "error 2202E");
    CHECK(f("a int[] := '{{1,2},{3,4}}';", "a := a || 9;") == "error 22000");
    CHECK(f("a int[] := '{1}';", "a := a || 2::bigint;") == "{1,2}");
    CHECK(f("a int[] := '{1}';", "a := a || 5000000000;") == "error 22003");
    CHECK(f("a int[] := '{1}';", "a[2] := 2.6;") == "{1,3}");
    CHECK(f("a int[];", "a := a || NULL::int;") == "{NULL}");
    CHECK(f("a int[] := '{1}';", "a := NULL || a; a := a || a;") == "{1,1}");
    CHECK(f("a int[] := '[2147483645:2147483645]={1}';", "a := a || 2;") == "[2147483645:2147483646]={1,2}");
    CHECK(f("a varchar(2)[] := '{ab}';", "a := a || 'cde'::varchar;") == "error 22001");
    CHECK(f("a varchar(2)[] := '{ab}';", "a[2] := 'cde';") == "error 22001");
    // A record's array.
    exec(db, "CREATE TYPE pt AS (n int, xs int[])");
    CHECK(f("r pt;", "r.xs := '{1}'; r.xs := r.xs || 2; r.xs[1] := 5;", "r::text") == "(,\"{5,2}\")");
}

TEST_CASE("sql sizes: an array's assignment in UPDATE", "[sql][sizes]")
{
    auto db = memory();
    exec(db, "CREATE TABLE t(a int[], s text[]); INSERT INTO t VALUES ('{1,2,3}', '{a,NULL,ccc}')");
    auto after = [&](std::string_view set) {
        exec(db, "BEGIN");
        exec(db, std::format("UPDATE t SET {}", set));
        const auto r = one(db, "SELECT a::text || s::text FROM t");
        exec(db, "ROLLBACK");
        return r;
    };
    CHECK(after("a[2] = NULL, s[2] = 'longer'") == "{1,NULL,3}{a,longer,ccc}");
    CHECK(after("a[4] = 4, s[4] = NULL") == "{1,2,3,4}{a,NULL,ccc,NULL}");
    CHECK(after("a[6] = 6, s[1] = ''") == "{1,2,3,NULL,NULL,6}{\"\",NULL,ccc}");
    CHECK(after("a[0] = 0, s[3] = s[1]") == "[0:3]={0,1,2,3}{a,NULL,a}");
}

TEST_CASE("sql sizes: a moving frame's sums are its rows' sums", "[sql][sizes]")
{
    auto db = memory();
    exec(db, "CREATE TABLE t(id int, g int, k int, a int, b bigint, n numeric, f float8)");
    exec(db, "INSERT INTO t SELECT i, i % 3, CASE WHEN i % 7 = 0 THEN NULL ELSE i * 31 % 29 END, CASE WHEN i % 5 = 0 THEN NULL ELSE i * 17 % 41 - 20 END, "
             "CASE WHEN i % 4 = 0 THEN NULL ELSE i * 9000000000 END, i / 7.0, i / 3.0 FROM generate_series(1, 90) i");
    std::mt19937 rng(10);
    auto pick = [&](std::initializer_list<const char*> of) { return std::string(*(of.begin() + rng() % of.size())); };
    size_t frames = 0;
    for (int round = 0; round < 400; round++) {
        const std::string mode = pick({"ROWS", "RANGE", "GROUPS"});
        auto bound = [&](bool start) {
            const auto n = std::to_string(rng() % 6);
            return start ? pick({"UNBOUNDED PRECEDING", "n PRECEDING", "n PRECEDING", "CURRENT ROW", "n FOLLOWING"})
                         : pick({"UNBOUNDED FOLLOWING", "n FOLLOWING", "n FOLLOWING", "CURRENT ROW", "n PRECEDING"});
        };
        auto with = [&](std::string b) {
            if (b.starts_with("n ")) b = std::to_string(rng() % 6) + b.substr(1);
            return b;
        };
        const std::string from = with(bound(true)), to = with(bound(false));
        const std::string order = pick({"k", "k DESC", "k NULLS FIRST", "k DESC NULLS LAST"}) + (mode == "ROWS" ? ", id" : "");
        const std::string w = std::format("OVER ({}ORDER BY {} {} BETWEEN {} AND {}{})", pick({"", "PARTITION BY g "}), order, mode, from, to,
                                          pick({"", "", "", " EXCLUDE CURRENT ROW", " EXCLUDE GROUP", " EXCLUDE TIES", " EXCLUDE NO OTHERS"}));
        const std::string filter = pick({"", "", " FILTER (WHERE a > 0)", " FILTER (WHERE id % 2 = 0)"});
        const std::string x = pick({"a", "a", "b", "n", "f"});
        // array_agg's value is made of the frame's rows anew.
        const std::string q = std::format(
            "SELECT count(*) || ' ' || count(*) FILTER (WHERE c IS DISTINCT FROM coalesce(cardinality(r), 0) OR cx IS DISTINCT FROM (SELECT count(y) FROM unnest(r) y) "
            "OR s IS DISTINCT FROM (SELECT sum(y) FROM unnest(r) y) OR m IS DISTINCT FROM (SELECT avg(y) FROM unnest(r) y)) "
            "FROM (SELECT count(*){1} {2} AS c, count({0}){1} {2} AS cx, sum({0}){1} {2} AS s, avg({0}){1} {2} AS m, array_agg({0}){1} {2} AS r FROM t) z",
            x, filter, w);
        const std::string got = one(db, q);
        if (got.starts_with("error 42P20")) continue;   // a frame that ends before its start
        INFO(q);
        // (f, too: a sum of floats is the frame's own, in its order, never by taking rows away)
        CHECK(got == "90 0");
        frames++;
    }
    CHECK(frames > 250);
    // One that computes each frame anew can be stopped.
    exec(db, "SET statement_timeout = '50ms'");
    const auto start = std::chrono::steady_clock::now();
    CHECK(one(db, "SELECT sum(m) FROM (SELECT min(i) OVER (ORDER BY i ROWS BETWEEN 20000 PRECEDING AND 20000 FOLLOWING EXCLUDE CURRENT ROW) AS m "
                  "FROM generate_series(1, 200000) i) x") == "error 57014");
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(20));
    exec(db, "RESET statement_timeout");
}

TEST_CASE("sql sizes: long chains of AND and OR", "[sql][sizes]")
{
    auto db = memory();
    exec(db, "CREATE TABLE t(a int, b int); INSERT INTO t SELECT i, i * 2 FROM generate_series(1, 50) i");
    auto chain = [](std::string_view op, size_t n, auto&& item) {
        std::string s;
        for (size_t i = 0; i < n; i++) s += (i ? std::string(op) : std::string()) + item(i);
        return s;
    };
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    const std::vector<size_t> lengths{1, 2, 10, 65, 66, 1000};   // (their frames are large: 20 conditions, one in another, are too deep)
#else
    const std::vector<size_t> lengths{1, 2, 63, 64, 65, 66, 1000, 10000};
#endif
    for (const size_t n: lengths) {
        INFO(n);
        const size_t in = std::min<size_t>(n > 0 ? n - 1 : 0, 50);
        CHECK(one(db, "SELECT count(*) FROM t WHERE " + chain(" OR ", n, [](size_t i) { return std::format("a = {}", i); })) == std::to_string(in));
        CHECK(one(db, "SELECT count(*) FROM t WHERE " + chain(" AND ", n, [](size_t i) { return std::format("a <> {}", i); })) == std::to_string(50 - in));
        CHECK(one(db, "SELECT count(*) FROM t WHERE (a, b) IN (" + chain(", ", n, [](size_t i) { return std::format("({}, {})", i, i * 2); }) + ")") == std::to_string(in));
        CHECK(one(db, "SELECT count(*) FROM t WHERE " + chain(" OR ", n, [](size_t i) { return std::format("(a = {0} AND b = {0} * 2)", i); })) == std::to_string(in));
    }
    // The left ones first, and no more of them than needed.
    const std::string first = "a > 0 OR " + chain(" OR ", 200, [](size_t) { return std::string("1 / (a - a) = 1"); });
    CHECK(one(db, "SELECT count(*) FROM t WHERE " + first) == "50");
    CHECK(one(db, "SELECT count(*) FROM t WHERE " + chain(" OR ", 200, [](size_t) { return std::string("1 / (a - a) = 1"); }) + " OR a > 0") == "error 22012");
    // An error's place in a long chain.
    {
        const std::string q = "SELECT 1 FROM t WHERE " + chain(" OR ", 300, [](size_t i) { return i == 200 ? std::string("nosuch = 1") : std::string("a = 1"); });
        auto st = db.prepare(q);
        REQUIRE(!st);
        CHECK(sqlstate(st.error()) == "42703");
    }
    // A view, a CHECK: written as they were, without parentheses that the text had not.
    const std::string long_or = chain(" OR ", 100, [](size_t i) { return std::format("a = {}", i); });
    exec(db, "CREATE VIEW v AS SELECT a FROM t WHERE " + long_or);
    CHECK(one(db, "SELECT count(*) FROM v") == "50");
    CHECK(one(db, "SELECT pg_get_viewdef('v'::regclass) LIKE '%((a = 0) OR (a = 1) OR (a = 2)%(a = 98) OR (a = 99))%'") == "t");
    exec(db, "CREATE TABLE c(a int, CHECK (" + long_or + "))");
    CHECK(one(db, "SELECT pg_get_constraintdef(oid) LIKE 'CHECK (((a = 0) OR (a = 1) OR (a = 2)%(a = 98) OR (a = 99)))' FROM pg_constraint WHERE conrelid = 'c'::regclass") == "t");
    CHECK(one(db, "INSERT INTO c VALUES (100)") == "error 23514");
    // A short one keeps the parentheses that it had.
    exec(db, "CREATE VIEW w AS SELECT a FROM t WHERE a = 1 OR (a = 2 OR a = 3)");
    CHECK(one(db, "SELECT pg_get_viewdef('w'::regclass) LIKE '%((a = 1) OR ((a = 2) OR (a = 3)))%'") == "t");
}

TEST_CASE("sql sizes: a value has its type's modifier only when all that it is made of have it", "[sql][sizes]")
{
    auto db = memory();
    exec(db, "CREATE TABLE t(v varchar(3), n numeric(4,1), a varchar(3)[], c char(3)); INSERT INTO t VALUES ('abc', 1.2, '{abc,x}', 'a')");
    for (const char* x: {"greatest(v, 'zzzz'::varchar)", "coalesce(nullif(v, 'abc'), 'long'::varchar)", "(ARRAY[v, 'long'])[2]"}) {
        INFO(x);
        CHECK(one(db, std::format("UPDATE t SET v = {}", x)) == "error 22001");
    }
    CHECK(one(db, "UPDATE t SET n = greatest(n, 7.77) RETURNING n") == "7.8");
    CHECK(one(db, "UPDATE t SET a = a || 'long'::varchar") == "error 22001");
    CHECK(one(db, "UPDATE t SET a = array_replace(a, 'x', 'long')") == "error 22001");
    // What is compared is not cut.
    CHECK(one(db, "SELECT v = ANY('{abcd}') OR 'abcd' = ANY(a) OR a @> '{abcd}' OR a = '{abcd,x}' FROM t") == "f");
    CHECK(one(db, "SELECT array_position(a, 'abcd') FROM t") == "-");
    CHECK(one(db, "SELECT array_append(a, 'long')::text FROM t") == "{abc,x,long}");
    CHECK(one(db, "SELECT octet_length(c) || ' ' || bit_length(c) || ' ' || bit_length('\\x0102'::bytea) FROM t") == "3 8 16");
    // PL/pgSQL: a variable, a record's field.
    auto f = [&](std::string_view decl, std::string_view body) {
        exec(db, std::format("CREATE OR REPLACE FUNCTION f() RETURNS text LANGUAGE plpgsql AS $$ DECLARE {} BEGIN {} RETURN x::text; END $$", decl, body));
        return one(db, "SELECT f()");
    };
    CHECK(f("x varchar(2) := 'abc';", "") == "error 22001");
    CHECK(f("x numeric(4,1) := 1.25;", "x := x + 0.04;") == "1.3");
    CHECK(f("x numeric(4,1);", "SELECT 1.25 INTO x;") == "1.3");
    CHECK(f("x t;", "x.v := 'abcd'::varchar;") == "error 22001");
    CHECK(f("x t;", "x.n := 1.25; x.a[2] := 'q';") == "(,1.3,[2:2]={q},)");
    CHECK(f("x t.v%TYPE;", "x := 'abcd';") == "error 22001");
}

TEST_CASE("sql sizes: an array with one item more, the item from a run's rows", "[sql][sizes]")
{
    // The number's text, which it has not, was read for the room to reserve.
    auto db = memory();
    exec(db, "PREPARE q AS WITH r(i) AS MATERIALIZED (SELECT 1 UNION ALL SELECT 2) SELECT string_agg((array_append('{5}'::int4[], i))::text, ' ' ORDER BY i) FROM r;"
             "PREPARE p AS WITH r(i) AS MATERIALIZED (SELECT 1.5) SELECT ('{5}'::numeric[] || i)::text || ('{5}'::float8[] || i::float8)::text FROM r");
    for (int k = 0; k < 5; k++) {
        CHECK(one(db, "EXECUTE q") == "{5,1} {5,2}");
        CHECK(one(db, "EXECUTE p") == "{5,1.5}{5,1.5}");
    }
}
