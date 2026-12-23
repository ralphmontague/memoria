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

// Ordered-set and hypothetical-set aggregates, WITHIN GROUP (docs/sql-pg-gaps-design.md,
// G18): their values, their errors with PostgreSQL's texts and codes, their laws over
// random groups, and a sorted input past work_mem.

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <format>
#include <random>
#include <string>

using namespace memoria;
using namespace memoria::sql;

namespace {

void exec(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    if (!r) FAIL(std::string(text) + ": " + to_string(r.error()));
}

// The rows of a query, a line each, columns by '|' (NULL as "null").
std::string rows(Database& db, std::string_view sql)
{
    auto st = db.prepare(sql);
    if (!st) FAIL(std::string(sql) + ": " + to_string(st.error()));
    std::string out;
    while (true) {
        auto r = st->step();
        if (!r) FAIL(std::string(sql) + ": " + to_string(r.error()));
        if (!*r) break;
        std::string line;
        for (size_t i = 0; i < st->column_count(); i++) {
            auto t = format(st->column(i));
            line += (i ? "|" : "") + (t ? std::string(*t) : std::string("null"));
        }
        out += (out.empty() ? "" : "\n") + line;
    }
    return out;
}

std::string error_of(Database& db, std::string_view sql)
{
    auto r = db.exec(sql);
    if (r) return "none";
    std::string s = sqlstate(r.error()) + ": " + sql_message(r.error());
    if (auto d = sql_detail(r.error()); !d.empty()) s += "\nDETAIL: " + d;
    return s;
}

void fill(Database& db)
{
    exec(db, "CREATE TABLE t (g int, x float8, i interval, s text)");
    exec(db, "INSERT INTO t VALUES (1, 1, '1 day', 'a'), (1, 2, '2 days', 'b'), (1, 3, '3 days', 'b'), (1, 4, '4 days', 'c'), "
             "(2, 10, '1 hour', 'z'), (2, NULL, NULL, NULL)");
}

}

TEST_CASE("sql ordered-set aggregates: percentile_cont, percentile_disc, mode", "[sql][g18]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    fill(db);
    CHECK(rows(db, "SELECT g, percentile_cont(0.5) WITHIN GROUP (ORDER BY x), percentile_disc(0.5) WITHIN GROUP (ORDER BY x), "
                   "percentile_cont(0.25) WITHIN GROUP (ORDER BY i), mode() WITHIN GROUP (ORDER BY s) FROM t GROUP BY g ORDER BY g") ==
          "1|2.5|2|1 day 18:00:00|b\n"
          "2|10|10|01:00:00|z");
    // Fractions in an array: a result each, a NULL fraction's NULL.
    CHECK(rows(db, "SELECT percentile_cont(ARRAY[0, 0.25, NULL, 1]) WITHIN GROUP (ORDER BY x), "
                   "percentile_disc(ARRAY[0.1, 0.9]) WITHIN GROUP (ORDER BY s DESC) FROM t") == "{1,2,NULL,10}|{z,a}");
    // A NULL fraction; no rows; FILTER.
    CHECK(rows(db, "SELECT percentile_cont(NULL) WITHIN GROUP (ORDER BY x), "
                   "percentile_disc(0.5) WITHIN GROUP (ORDER BY x) FILTER (WHERE g = 1) FROM t") == "null|2");
    CHECK(rows(db, "SELECT percentile_cont(0.5) WITHIN GROUP (ORDER BY x), mode() WITHIN GROUP (ORDER BY s) FROM t WHERE false") ==
          "null|null");
    // Of equally frequent values mode's the first in the order.
    CHECK(rows(db, "SELECT mode() WITHIN GROUP (ORDER BY v), mode() WITHIN GROUP (ORDER BY v DESC) "
                   "FROM (VALUES (3), (1), (3), (1), (2)) AS q(v)") == "1|3");
    // A view keeps them (G18's L3 field) and prints them as PostgreSQL's ruleutils.
    exec(db, "CREATE VIEW v AS SELECT g, percentile_cont(0.5) WITHIN GROUP (ORDER BY x) AS p FROM t GROUP BY g");
    CHECK(rows(db, "SELECT * FROM v ORDER BY g") == "1|2.5\n2|10");
    CHECK(rows(db, "SELECT pg_get_viewdef('v'::regclass)") ==
          " SELECT g,\n    percentile_cont((0.5)::double precision) WITHIN GROUP (ORDER BY x) AS p\n   FROM t\n  GROUP BY g;");
}

TEST_CASE("sql hypothetical-set aggregates: rank, dense_rank, percent_rank, cume_dist", "[sql][g18]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    fill(db);
    CHECK(rows(db, "SELECT rank(3) WITHIN GROUP (ORDER BY x), dense_rank(3) WITHIN GROUP (ORDER BY x), "
                   "percent_rank(3) WITHIN GROUP (ORDER BY x), cume_dist(3) WITHIN GROUP (ORDER BY x) FROM t") ==
          "3|3|0.3333333333333333|0.5714285714285714");
    // Several keys, a direction, NULLs where the sort puts them.
    CHECK(rows(db, "SELECT rank(3, 'b') WITHIN GROUP (ORDER BY x DESC, s), cume_dist(NULL) WITHIN GROUP (ORDER BY x) FROM t") == "4|1");
    CHECK(rows(db, "SELECT dense_rank(3) WITHIN GROUP (ORDER BY v) FROM (VALUES (1), (1), (2), (2), (5)) AS q(v)") == "3");
    // No rows: the hypothetical row alone.
    CHECK(rows(db, "SELECT rank(1) WITHIN GROUP (ORDER BY x), dense_rank(1) WITHIN GROUP (ORDER BY x), "
                   "percent_rank(1) WITHIN GROUP (ORDER BY x), cume_dist(1) WITHIN GROUP (ORDER BY x) FROM t WHERE false") == "1|1|0|1");
}

TEST_CASE("sql ordered-set aggregates: errors", "[sql][g18]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    fill(db);
    CHECK(error_of(db, "SELECT percentile_cont(1.5) WITHIN GROUP (ORDER BY x) FROM t") ==
          "22003: percentile value 1.5 is not between 0 and 1");
    CHECK(error_of(db, "SELECT percentile_disc(ARRAY[0.5, -1]) WITHIN GROUP (ORDER BY x) FROM t") ==
          "22003: percentile value -1 is not between 0 and 1");
    CHECK(error_of(db, "SELECT percentile_cont(0.5) FROM t") == "42809: WITHIN GROUP is required for ordered-set aggregate percentile_cont");
    CHECK(error_of(db, "SELECT sum(x) WITHIN GROUP (ORDER BY x) FROM t") ==
          "42809: sum is not an ordered-set aggregate, so it cannot have WITHIN GROUP");
    CHECK(error_of(db, "SELECT lower(s) WITHIN GROUP (ORDER BY x) FROM t") ==
          "42809: WITHIN GROUP specified, but lower is not an aggregate function");
    CHECK(error_of(db, "SELECT percentile_cont(0.5) WITHIN GROUP (ORDER BY x) OVER () FROM t") ==
          "0A000: OVER is not supported for ordered-set aggregate percentile_cont");
    CHECK(error_of(db, "SELECT percentile_cont(0.5 ORDER BY x) WITHIN GROUP (ORDER BY x) FROM t") ==
          "42601: cannot use multiple ORDER BY clauses with WITHIN GROUP");
    CHECK(error_of(db, "SELECT rank(1, 2) WITHIN GROUP (ORDER BY x) FROM t") ==
          "42883: function rank(integer, integer ORDER BY double precision) does not exist\n"
          "DETAIL: No function of that name accepts the given argument types.");
    CHECK(error_of(db, "SELECT percentile_cont(0.5) WITHIN GROUP (ORDER BY s) FROM t") ==
          "42883: function percentile_cont(double precision ORDER BY text) does not exist\n"
          "DETAIL: No function of that name accepts the given argument types.");
    CHECK(error_of(db, "SELECT rank('x') WITHIN GROUP (ORDER BY x) FROM t").starts_with("22P02: "));
    CHECK(error_of(db, "SELECT rank(true) WITHIN GROUP (ORDER BY x) FROM t") ==
          "42804: WITHIN GROUP types boolean and double precision cannot be matched");
    CHECK(error_of(db, "SELECT x FROM t WHERE mode() WITHIN GROUP (ORDER BY x) > 0") ==
          "42803: aggregate functions are not allowed in WHERE");
    // A user function of the name is called without WITHIN GROUP.
    exec(db, "CREATE FUNCTION mode(a int) RETURNS int LANGUAGE sql AS 'SELECT a * 2'");
    CHECK(rows(db, "SELECT mode(21)") == "42");
}

TEST_CASE("sql ordered-set aggregates: laws over random groups", "[sql][g18]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    std::mt19937_64 rng(18);
    exec(db, "CREATE TABLE r (g int, x int)");
    // Groups of 5 rows (f * (n - 1) whole at the quarters), values with duplicates.
    std::string ins = "INSERT INTO r VALUES ";
    for (int g = 0; g < 40; g++) {
        for (int k = 0; k < 5; k++) ins += std::format("{}({}, {})", g || k ? ", " : "", g, int(rng() % 7));
    }
    exec(db, ins);
    // percentile_disc(0) = min, (1) = max; percentile_cont between them and equal to
    // percentile_disc where f * (n - 1) is whole.
    CHECK(rows(db, "SELECT count(*) FROM (SELECT g, min(x) AS lo, max(x) AS hi, "
                   "percentile_disc(0) WITHIN GROUP (ORDER BY x) AS d0, percentile_disc(1) WITHIN GROUP (ORDER BY x) AS d1, "
                   "percentile_cont(0.3) WITHIN GROUP (ORDER BY x) AS c3 FROM r GROUP BY g) q "
                   "WHERE d0 <> lo OR d1 <> hi OR c3 < lo OR c3 > hi") == "0");
    for (const char* f: {"0", "0.25", "0.5", "0.75", "1"}) {
        CHECK(rows(db, std::format("SELECT count(*) FROM (SELECT g, percentile_cont({0}) WITHIN GROUP (ORDER BY x) AS c, "
                                   "percentile_disc({0}) WITHIN GROUP (ORDER BY x) AS d FROM r GROUP BY g) q WHERE c <> d", f)) == "0");
    }
    // rank(v) of a value present is rank() OVER of its first row, dense_rank's too;
    // cume_dist of a value above all is 1.
    for (int v = 0; v < 7; v++) {
        const auto hyp = rows(db, std::format("SELECT rank({0}) WITHIN GROUP (ORDER BY x), dense_rank({0}) WITHIN GROUP (ORDER BY x), "
                                              "cume_dist(100) WITHIN GROUP (ORDER BY x) FROM r", v));
        const auto win = rows(db, std::format("SELECT min(rk), min(dr), 1 FROM (SELECT x, rank() OVER (ORDER BY x) AS rk, "
                                              "dense_rank() OVER (ORDER BY x) AS dr FROM r) q WHERE x = {}", v));
        if (win != "null|null|1") CHECK(hyp == win);
    }
}

TEST_CASE("sql ordered-set aggregates: a sorted input past work_mem", "[sql][g18]")
{
    auto dbx = Database::open();
    REQUIRE(dbx);
    auto& db = *dbx;
    exec(db, "CREATE TABLE big (g int, x int)");
    exec(db, "INSERT INTO big SELECT n % 3, (n * 7919) % 100003 FROM generate_series(1, 60000) AS n");
    exec(db, "SET work_mem = '64kB'");
    const auto want = rows(db, "SELECT g, (SELECT x FROM big b WHERE b.g = a.g ORDER BY x OFFSET 9999 LIMIT 1) "
                               "FROM (SELECT DISTINCT g FROM big) a ORDER BY g");
    CHECK(rows(db, "SELECT g, percentile_disc(0.5) WITHIN GROUP (ORDER BY x) FROM big GROUP BY g ORDER BY g") == want);
}
