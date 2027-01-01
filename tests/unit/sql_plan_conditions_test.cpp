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

// Where a plan's conditions are computed (docs/sql-plan-conditions-design.md): below outer joins, once before the rows,
// by an index that the statement makes.
//
// The law: `c` and `(c OR random() < 0)` are one condition, and the second stays where it is written, since it is not
// steady. A query gives the same rows with either.

#include <memoria/sql/database.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <format>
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
    if (!r) FAIL(std::string(text) + ": " + sql_message(r.error()));
}

// The rows, sorted; an error's SQLSTATE.
std::vector<std::string> rows(Database& db, std::string_view sql)
{
    auto st = db.prepare(sql);
    if (!st) return {"error " + std::string(sqlstate(st.error()))};
    std::vector<std::string> out;
    while (true) {
        auto r = st->step();
        if (!r) return {"error " + std::string(sqlstate(r.error()))};
        if (!*r) break;
        std::string line;
        for (size_t i = 0; i < st->column_count(); i++) {
            auto t = format(st->column(i));
            line += (i ? "|" : "") + (t ? std::string(*t) : std::string("-"));
        }
        out.push_back(std::move(line));
    }
    std::ranges::sort(out);
    return out;
}

std::string one(Database& db, std::string_view sql)
{
    const auto r = rows(db, sql);
    return r.empty() ? std::string("none") : r[0];
}

// A plan's lines, indents and all.
std::string plan(Database& db, std::string_view sql)
{
    auto st = db.prepare("EXPLAIN " + std::string(sql));
    if (!st) FAIL(std::string(sql) + ": " + sql_message(st.error()));
    std::string out;
    while (true) {
        auto r = st->step();
        REQUIRE(r);
        if (!*r) break;
        std::string line(*format(st->column(0)));
        const size_t at = line.find("->  ");
        out += (out.empty() ? "" : "; ") + (at == std::string::npos ? line : line.substr(at + 4));
    }
    return out;
}

bool has(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

std::string held(const std::string& c) { return "(" + c + " OR random() < 0)"; }

Database three_tables()
{
    auto db = memory();
    exec(db, "CREATE TABLE t(id int PRIMARY KEY, k int, s text); CREATE TABLE u(id int PRIMARY KEY, k int, s text); CREATE TABLE v(id int, k bigint, s text)");
    exec(db, "INSERT INTO t SELECT i, CASE WHEN i % 5 = 0 THEN NULL ELSE i % 7 END, 's' || i % 4 FROM generate_series(1, 23) i");
    exec(db, "INSERT INTO u SELECT i, CASE WHEN i % 6 = 0 THEN NULL ELSE i % 9 END, CASE WHEN i % 4 = 0 THEN NULL ELSE 's' || i % 5 END FROM generate_series(1, 19) i");
    exec(db, "INSERT INTO v SELECT i % 11, CASE WHEN i % 3 = 0 THEN NULL ELSE i % 8 END, 's' || i % 6 FROM generate_series(1, 17) i");
    exec(db, "CREATE VIEW tu AS SELECT t.id, t.k, u.id AS uid, u.k AS uk, u.s AS us FROM t LEFT JOIN u ON u.k = t.k");
    exec(db, "CREATE VIEW vs AS SELECT k, count(*) AS n, min(id) AS least FROM v GROUP BY k");
    return db;
}

}

TEST_CASE("sql plan conditions: P1 below an outer join", "[sql][plan_conditions]")
{
    auto db = memory();
    exec(db, "CREATE TABLE a(id int PRIMARY KEY, x int, y int); CREATE TABLE b(id int PRIMARY KEY, x int, y int); CREATE TABLE c(id int PRIMARY KEY, x int, y int)");
    exec(db, "INSERT INTO a SELECT i, i % 50, i FROM generate_series(1, 1000) i; INSERT INTO b SELECT i, i % 50, i FROM generate_series(1, 1000) i; INSERT INTO c SELECT i, i % 50, i FROM generate_series(1, 1000) i");
    exec(db, "CREATE INDEX b_x ON b(x)");
    // Of the kept side: read by its index, and few rows then find the other side's by its.
    auto p = plan(db, "SELECT * FROM a LEFT JOIN b ON b.x = a.x WHERE a.id < 5");
    CHECK(has(p, "Index Scan a (range of id)"));
    p = plan(db, "SELECT * FROM a LEFT JOIN b ON b.x = a.x WHERE a.id = 5");
    CHECK(has(p, "Bind Left Join (per row)"));
    CHECK(has(p, "Index Scan b (x)"));
    p = plan(db, "SELECT * FROM a RIGHT JOIN c ON c.x = a.x WHERE c.id = 5");
    CHECK(has(p, "Index Scan c (id)"));
    CHECK(has(p, "Hash Right Join"));
    // Of the padded side: the join need not pad.
    p = plan(db, "SELECT * FROM a LEFT JOIN c ON c.x = a.x WHERE c.y > 5");
    CHECK(has(p, "Hash Inner Join"));
    p = plan(db, "SELECT * FROM a FULL JOIN c ON c.x = a.x WHERE c.y > 5");
    CHECK(has(p, "Hash Right Join"));
    p = plan(db, "SELECT * FROM a FULL JOIN c ON c.x = a.x WHERE c.y + a.y > 5");
    CHECK(has(p, "Hash Inner Join"));
    p = plan(db, "SELECT * FROM a FULL JOIN c ON c.x = a.x WHERE coalesce(c.y, 0) > 5");
    CHECK(has(p, "Hash Full Join"));
    p = plan(db, "SELECT * FROM a LEFT JOIN c ON c.x = a.x WHERE c.y IS NULL");
    CHECK(has(p, "Hash Left Join"));
    CHECK(has(plan(db, "SELECT * FROM a LEFT JOIN c ON c.x = a.x WHERE c.y IS NOT NULL"), "Hash Inner Join"));
    CHECK(has(plan(db, "SELECT * FROM a LEFT JOIN c ON c.x = a.x WHERE c.y > 1 OR a.y > 1"), "Hash Left Join"));
    CHECK(has(plan(db, "SELECT * FROM a LEFT JOIN c ON c.x = a.x WHERE c.y > 1 OR c.y < 0"), "Hash Inner Join"));
    // A join above says so too, by its ON.
    CHECK(has(plan(db, "SELECT * FROM a LEFT JOIN c ON c.x = a.x JOIN b ON b.id = c.y"), "Hash Inner Join"));
    CHECK(!has(plan(db, "SELECT * FROM a LEFT JOIN c ON c.x = a.x JOIN b ON b.id = c.y"), "Left"));
    CHECK(has(plan(db, "SELECT * FROM a LEFT JOIN c ON c.x = a.x JOIN b ON b.id = a.y"), "Left"));
    // ON's of the padded side: before the join, by an index if there is one.
    CHECK(has(plan(db, "SELECT * FROM a LEFT JOIN c ON c.x = a.x AND c.id = 5"), "Index Scan c (id)"));
    CHECK(has(plan(db, "SELECT * FROM a LEFT JOIN c ON c.x = a.x AND c.y = 5"), "Hash Left Join (1 keys); Scan a; Filter; Scan c"));
    // ON's of the kept side decides who is matched, not who is there.
    CHECK(has(plan(db, "SELECT * FROM a LEFT JOIN c ON c.x = a.x AND a.id = 5"), "Hash Left Join (1 keys); Scan a; Scan c"));
    // Through a view's columns.
    exec(db, "CREATE VIEW av AS SELECT a.id, a.x, c.y AS cy FROM a LEFT JOIN c ON c.x = a.x");
    CHECK(has(plan(db, "SELECT * FROM av WHERE id BETWEEN 5 AND 7"), "Index Scan a (range of id)"));
    CHECK(has(plan(db, "SELECT * FROM av WHERE cy > 7"), "Hash Inner Join"));
    // A condition that can fail is not computed on rows that the view does not show.
    CHECK(has(plan(db, "SELECT * FROM av WHERE 10 / cy > 7"), "Hash Left Join"));
}

TEST_CASE("sql plan conditions: P2 once, before the rows", "[sql][plan_conditions]")
{
    auto db = memory();
    exec(db, "CREATE TABLE a(id int PRIMARY KEY, x int); CREATE TABLE b(id int PRIMARY KEY, x int); CREATE SEQUENCE q");
    exec(db, "INSERT INTO a SELECT i, i % 50 FROM generate_series(1, 1000) i; INSERT INTO b SELECT i, i % 50 FROM generate_series(1, 1000) i");
    CHECK(has(plan(db, "SELECT * FROM a, b WHERE a.x = b.x AND current_setting('server_version') = 'none'"), "One-Time Filter"));
    CHECK(has(plan(db, "SELECT * FROM a WHERE EXISTS (SELECT 1 FROM b WHERE x = 1)"), "One-Time Filter"));
    CHECK(!has(plan(db, "SELECT * FROM a WHERE random() < 0.5"), "One-Time"));
    CHECK(!has(plan(db, "SELECT * FROM a WHERE TRUE"), "Filter"));
    // A volatile function is called for each row, as PostgreSQL's.
    CHECK(one(db, "SELECT count(*) FROM a WHERE nextval('q') > 0") == "1000");
    CHECK(one(db, "SELECT currval('q')") == "1000");
    // One in a subquery that reads nothing outside: once.
    CHECK(one(db, "SELECT count(*) FROM a WHERE (SELECT nextval('q')) > 0") == "1000");
    CHECK(one(db, "SELECT currval('q')") == "1001");
    CHECK(one(db, "SELECT count(*) FROM a WHERE EXISTS (SELECT 1 FROM b, b b2 WHERE a.x = 7 AND b.x = b2.x)") == "20");
    CHECK(one(db, "SELECT count(*) FROM a LEFT JOIN b ON false") == "1000");
    CHECK(one(db, "SELECT count(b.id) FROM a LEFT JOIN b ON false") == "0");
    CHECK(one(db, "SELECT count(*) FROM a WHERE NULL") == "0");
}

TEST_CASE("sql plan conditions: P3 an index for the statement's time", "[sql][plan_conditions]")
{
    auto db = memory();
    exec(db, "CREATE TABLE a(id int PRIMARY KEY, x int, s text); CREATE TABLE b(id int PRIMARY KEY, x bigint, s varchar(10))");
    exec(db, "INSERT INTO a SELECT i, i % 290, 's' || i FROM generate_series(1, 600) i; INSERT INTO b SELECT i, nullif(i % 300, 7), 's' || i % 200 FROM generate_series(1, 700) i");
    CHECK(has(plan(db, "SELECT * FROM a, LATERAL (SELECT count(*) FROM b WHERE b.x = a.x) q"), "Scan b (statement's index: x)"));
    CHECK(has(plan(db, "SELECT * FROM a, LATERAL (SELECT count(*) FROM b WHERE b.x = a.x AND lower(b.s) = a.s) q"), "Scan b (statement's index: x, s)"));
    CHECK(has(plan(db, "SELECT * FROM a, LATERAL (SELECT count(*) FROM b WHERE b.id = a.x) q"), "Index Scan b (id)"));
    // A key of both rows is another one for each outer row.
    CHECK(!has(plan(db, "SELECT * FROM a, LATERAL (SELECT count(*) FROM b WHERE b.x + a.x = a.id) q"), "statement's index"));
    CHECK(!has(plan(db, "SELECT * FROM a, LATERAL (SELECT count(*) FROM b WHERE b.x > a.x) q"), "statement's index"));
    const std::vector<std::string> queries = {
        "SELECT count(*) FROM a WHERE EXISTS (SELECT 1 FROM b WHERE {})",
        "SELECT count(*) FROM a WHERE NOT EXISTS (SELECT 1 FROM b WHERE {})",
        "SELECT sum((SELECT count(*) FROM b WHERE {})) FROM a",
        "SELECT sum(x) FROM a WHERE x IN (SELECT id % 100 FROM b WHERE {})",
        "SELECT sum(q.n) FROM a, LATERAL (SELECT max(id) AS n FROM b WHERE {}) q",
    };
    for (const char* key: {"b.x = a.x", "b.s = a.s", "a.id = b.x AND b.s = a.s", "b.x = a.x AND b.id > a.id"}) {
        for (const auto& q: queries) {
            const std::string fast = std::vformat(q, std::make_format_args(key)), k = held(key);
            const std::string slow = std::vformat(q, std::make_format_args(k));
            INFO(fast);
            const auto r = rows(db, fast);
            CHECK(r == rows(db, slow));
            CHECK(r[0].find("error") == std::string::npos);
        }
    }
    // Past work_mem the table is read as before.
    exec(db, "INSERT INTO b SELECT i, i % 1000, 's' FROM generate_series(1001, 10000) i; SET work_mem = '64kB'");
    const auto small = one(db, "SELECT sum((SELECT count(*) FROM b WHERE b.x = a.x)) FROM a WHERE id < 50");
    exec(db, "SET work_mem = '4MB'");
    CHECK(small == one(db, "SELECT sum((SELECT count(*) FROM b WHERE b.x = a.x)) FROM a WHERE id < 50"));
    // A statement that changes the table it asks: the rows before it.
    exec(db, "UPDATE b SET id = b.id + 50000 + (SELECT count(*) FROM b y WHERE y.x = b.x) * 0");
    CHECK(one(db, "SELECT count(*), min(id) FROM b") == "9700|50001");
}

TEST_CASE("sql plan conditions: P4 a joined statement's few rows by their key", "[sql][plan_conditions]")
{
    auto db = memory();
    exec(db, "CREATE TABLE a(id int PRIMARY KEY, x int); CREATE TABLE c(k text, n int, x int, PRIMARY KEY (n, k)); CREATE TABLE p(k int, n int, x int, PRIMARY KEY (k, n)) PARTITION BY LIST (k)");
    exec(db, "CREATE TABLE p1 PARTITION OF p FOR VALUES IN (1); CREATE TABLE p2(x int, n int NOT NULL, k int NOT NULL); ALTER TABLE p ATTACH PARTITION p2 FOR VALUES IN (2); CREATE TABLE n(x int); CREATE INDEX ON n(x)");
    auto fill = [&] {
        exec(db, "TRUNCATE a, c, p, n; INSERT INTO a SELECT i, i FROM generate_series(1, 400) i; INSERT INTO c SELECT 'k' || i % 7, i, i FROM generate_series(1, 400) i");
        exec(db, "INSERT INTO p SELECT 1 + i % 2, i, i FROM generate_series(1, 400) i; INSERT INTO n SELECT nullif(i, 7) FROM generate_series(1, 400) i");
    };
    // `few` rows joined, then many: the same is done to the few.
    const std::string few = "(SELECT i FROM generate_series(3, 390, 43) i)", many = "(SELECT i FROM generate_series(3, 390, 43) i UNION ALL SELECT 1000 + i FROM generate_series(1, 400) i)";
    for (const char* t: {"a", "c", "p", "n"}) {
        const std::string name = t, key = name == "a" ? "id" : name == "n" ? "x" : "n";
        for (const std::string& made: {"UPDATE " + name + " SET x = " + name + ".x + 1000 FROM {} j(i) WHERE " + name + "." + key + " = j.i RETURNING " + name + ".*, j.i",
                                       "DELETE FROM " + name + " USING {} j(i) WHERE " + name + "." + key + " = j.i AND " + name + ".x <> 46 RETURNING " + name + ".*",
                                       "MERGE INTO " + name + " USING {} j(i) ON " + name + "." + key + " = j.i WHEN MATCHED AND " + name + ".x > 100 THEN DELETE WHEN MATCHED THEN UPDATE SET x = 0 RETURNING merge_action(), " + name + ".*"}) {
            std::vector<std::string> done[2], left[2];
            for (int i = 0; i < 2; i++) {
                fill();
                const std::string text = std::vformat(made, std::make_format_args(i ? many : few));
                INFO(text);
                done[i] = rows(db, text);
                left[i] = rows(db, "SELECT * FROM " + name);
                CHECK(done[i].size() >= 8);
            }
            CHECK(done[0] == done[1]);
            CHECK(left[0] == left[1]);
        }
    }
    // The large table written first is read by the few rows' values, by its index only.
    exec(db, "TRUNCATE a, n; INSERT INTO a SELECT i, i FROM generate_series(1, 9000) i; INSERT INTO n SELECT i FROM generate_series(1, 9000) i; CREATE TABLE few(i int); INSERT INTO few VALUES (5), (7), (5), (NULL), (99999)");
    for (const char* from: {"a, few j WHERE a.id = j.i", "a JOIN few j ON a.id = j.i", "a, (VALUES (5), (7), (5), (NULL), (99999)) j(i) WHERE a.id = j.i AND a.x > 0"}) {
        const std::string q = std::string("SELECT a.*, j.i FROM ") + from;
        INFO(q);
        CHECK(has(plan(db, q), "Index Scan a (id)"));
        CHECK(rows(db, q) == std::vector<std::string>{"5|5|5", "5|5|5", "7|7|7"});
    }
    CHECK(has(plan(db, "SELECT 1 FROM a, few j WHERE a.x = j.i"), "Hash Inner Join"));
    CHECK(has(plan(db, "SELECT 1 FROM a, n j WHERE a.id = j.x"), "Hash Inner Join"));
    CHECK(one(db, "SELECT count(*) FROM a, few j, n WHERE a.id = j.i AND n.x = a.x") == "3");
}

TEST_CASE("sql plan conditions: P5 a hash table kept from run to run", "[sql][plan_conditions]")
{
    auto db = memory();
    exec(db, "CREATE TABLE e(a int, b int); INSERT INTO e SELECT i, i + 1 FROM generate_series(1, 3000) i; CREATE TABLE f(b int, s text); INSERT INTO f SELECT i, 's' || i % 10 FROM generate_series(1, 3000) i");
    // The step's rows look the others' up, whatever the order in FROM.
    for (const char* from: {"r JOIN e ON e.a = r.b", "e JOIN r ON e.a = r.b"}) {
        const std::string q = std::string("WITH RECURSIVE r(b) AS (SELECT 1 UNION ALL SELECT e.b FROM ") + from + ") SELECT count(*), max(b) FROM r";
        CHECK(has(plan(db, q), "Hash Inner Join (1 keys); WorkTable Scan; Scan e"));
        CHECK(one(db, q) == "3001|3001");
    }
    CHECK(one(db, "WITH RECURSIVE r(b, s) AS (SELECT 1, 'x' UNION ALL SELECT e.b, f.s FROM e JOIN r ON e.a = r.b LEFT JOIN f ON f.b = e.b AND f.s <> 's3') SELECT count(*), count(s) FROM r") == "3001|2700");
    // One that differs from run to run is made for each.
    exec(db, "CREATE SEQUENCE q");
    CHECK(one(db, "WITH RECURSIVE r(b, n) AS (SELECT 1, 0::bigint UNION ALL SELECT r.b + 1, x.n FROM r JOIN (SELECT nextval('q') AS n) x ON true WHERE r.b < 6) SELECT count(DISTINCT n) FROM r") == "6");
    CHECK(rows(db, "SELECT o.a, (SELECT count(*) FROM f JOIN (SELECT b FROM e WHERE e.a < o.a) x ON x.b = f.b) FROM e o WHERE o.a IN (1, 5, 9) ") == std::vector<std::string>{"1|0", "5|4", "9|8"});
    CHECK(rows(db, "SELECT o.a, (SELECT count(*) FROM f JOIN e ON e.b = f.b WHERE f.b < o.a) FROM e o WHERE o.a IN (1, 5, 9)") == std::vector<std::string>{"1|0", "5|3", "9|7"});
    // An index by both columns is read by both.
    exec(db, "CREATE INDEX ON e(a, b)");
    CHECK(has(plan(db, "SELECT o.a, z.n FROM e o, LATERAL (SELECT count(*) AS n FROM e WHERE e.a = o.a AND e.b < o.b) z"), "Index Scan e (a; range of b)"));
    // Of the same rows, by a key that differs: the frame's, or one that no run has twice.
    exec(db, "CREATE TABLE x(i int); CREATE TABLE y(i int); INSERT INTO x VALUES (1), (2), (3); INSERT INTO y VALUES (0), (1), (2)");
    for (const char* from: {"x JOIN y ON y.i + o.a = x.i", "y JOIN x ON y.i + o.a = x.i", "x LEFT JOIN y ON y.i + o.a = x.i", "x LEFT JOIN y ON y.i + o.a = x.i AND y.i < 5",
                            "y RIGHT JOIN x ON y.i + o.a = x.i", "x JOIN y ON y.i = x.i - o.a", "x JOIN (SELECT i FROM y OFFSET 0) y ON y.i + o.a = x.i"}) {
        CHECK(rows(db, std::string("SELECT o.a, (SELECT string_agg(y.i || '=' || x.i, ' ' ORDER BY x.i) FROM ") + from + ") FROM e o WHERE o.a < 4 ORDER BY 1") ==
              std::vector<std::string>{"1|0=1 1=2 2=3", "2|0=2 1=3", "3|0=3"});
    }
    CHECK(one(db, "SELECT sum((SELECT count(*) FROM x JOIN y ON y.i + nextval('q') * 0 + o.a = x.i)) FROM e o WHERE o.a < 4") == "6");
    const std::string before = one(db, "SELECT nextval('q')");
    CHECK(one(db, "SELECT sum((SELECT count(*) + o.a * 0 FROM x JOIN y ON y.i + nextval('q') * 0 = x.i)) FROM e o WHERE o.a < 4") == "6");
    CHECK(std::stoll(one(db, "SELECT nextval('q')")) == std::stoll(before) + 1 + 3 * 3);
}

// A range from outside, or a list, on its way to an index (docs/query-core-design.md, QC2c).
TEST_CASE("sql plan conditions: ranges through what makes rows of classes", "[sql][plan_conditions]")
{
    auto db = memory();
    exec(db, "CREATE TABLE t(a int PRIMARY KEY, b int, c text, n numeric); CREATE INDEX ON t(c); CREATE INDEX ON t(n)");
    exec(db, "INSERT INTO t SELECT i, i % 9, 'c' || i, i / 10.0 FROM generate_series(1, 600) i");
    exec(db, "CREATE VIEW wide AS SELECT a::bigint AS a, b::bigint AS b, c FROM t");
    exec(db, "CREATE VIEW sums AS SELECT a::bigint AS a, c, sum(b) AS s FROM t GROUP BY a, c");
    const auto by = [&](const std::string& from, const std::string& cond, std::string_view part, bool is = true) {
        const std::string q = "SELECT * FROM " + from + " WHERE " + cond;
        const std::string p = plan(db, q);
        INFO(q + ": " + p);
        CHECK(has(p, part) == is);
        CHECK(rows(db, q) == rows(db, "SELECT * FROM " + from + " WHERE " + held(cond)));
    };
    const std::string range = "Index Scan t (range of a)";
    for (const char* cond: {"a < 7", "a <= 7", "a > 590", "a >= 590", "7 > a", "a < 7 AND a > 2", "a < 7::bigint", "a < 3000000000 AND a > 595", "a > 3000000000"}) {
        by("t", cond, range);
        by("wide", cond, range);
        by("(SELECT DISTINCT a, c FROM t) q", cond, range);
        by("(SELECT DISTINCT a::bigint AS a, c FROM t) q", cond, range);
        by("sums", cond, range);
        by("(SELECT a, c FROM t UNION SELECT a, c FROM wide) q", cond, range);
        by("(SELECT a FROM t UNION ALL SELECT max(a) FROM t GROUP BY b) q", cond, range);
        by("(SELECT DISTINCT a, c FROM t WHERE b IS NOT NULL ORDER BY c) q", cond, range);
        by("(SELECT w.a, sum(t.a) FROM wide w JOIN t ON t.a = w.a GROUP BY w.a) q", cond, "range of a");
    }
    by("sums", "a IN (3, 5, 900)", "Index Scan t (a of 3 values)");
    by("wide", "a IN (3, 5, 900)", "Index Scan t (a of 3 values)");
    by("(SELECT DISTINCT c FROM t) q", "c < 'c2'", "range of c");
    by("(SELECT DISTINCT n FROM t) q", "n < 1.50", "range of n");
    // Not what is no column's range, and not through what a condition would change.
    by("sums", "s < 3", "Index", false);
    by("sums", "a + 0 < 7", "Index", false);
    by("(SELECT a, c FROM t ORDER BY b, a LIMIT 50) q", "a < 30", range, false);
    by("(SELECT DISTINCT ON (b) b, a FROM t ORDER BY b, a DESC) q", "a < 598", range, false);
    by("(SELECT DISTINCT ON (b) b, a FROM t ORDER BY b, a DESC) q", "a = 300", "Index Scan t", false);
    by("(SELECT DISTINCT ON (b) b, a FROM t ORDER BY b, a DESC) q", "b = 3 AND a = 300", "Index Scan t", false);
    by("(SELECT DISTINCT ON (a) b, a FROM t ORDER BY a, b) q", "a < 20 AND b > 1", range);
    by("(SELECT a, row_number() OVER (ORDER BY a DESC) AS r FROM t) q", "a < 7", range, false);
    by("(SELECT DISTINCT a FROM t) q", "a < (random() * 0)::int + 7", range, false);
    // Equal by a collation that is not the column's: asked where the rows are, and found by no index of other equalities.
    exec(db, "CREATE COLLATION ci (provider = icu, locale = 'und-u-ks-level2', deterministic = false); INSERT INTO t VALUES (1001, 1, 'C7', 1)");
    for (const char* cond: {"c COLLATE ci = 'C7'", "c COLLATE ci IN ('C7', 'x')", "c COLLATE ci <= 'C1'"}) {
        for (const char* from: {"t", "(SELECT DISTINCT c FROM t) q", "(SELECT c, count(*) AS n FROM t GROUP BY c) q"}) by(from, cond, "Index", false);
    }
    {
        const std::string q = "SELECT * FROM (DATALOG $$.output r r(c) :- t(c: c), r0(c). r0(c) :- t(c: c). r0(c) :- r(c).$$) q";
        INFO(plan(db, q));
        CHECK(has(plan(db, q), "Recursion (r, r0)"));
        CHECK(rows(db, q + " WHERE c COLLATE ci = 'C7' ORDER BY 1") == rows(db, "SELECT c FROM t WHERE c IN ('c7', 'C7') ORDER BY 1"));
    }
    exec(db, "DELETE FROM t WHERE a = 1001");
    // A varchar read as a text, and compared with one.
    exec(db, "CREATE TABLE s(a int, c varchar(9)); INSERT INTO s SELECT a, c FROM t; CREATE INDEX ON s(c); CREATE TABLE few(c text); INSERT INTO few VALUES ('c5'), ('c7'), (NULL), ('x')");
    for (const char* cond: {"c = 'c5'", "c < 'c12'", "c = 'c5'::text", "c IN ('c5', 'c6')"}) {
        by("s", cond, "Index Scan s");
        by("(SELECT a, c::text AS c FROM s) q", cond, "Index Scan s");
        by("(SELECT DISTINCT c::text AS c FROM s) q", cond, "Index Scan s");
    }
    by("(SELECT c::varchar(2) AS c FROM s) q", "c = 'c5'", "Index", false);
    CHECK(has(plan(db, "SELECT s.a FROM few JOIN s ON s.c = few.c"), "Index Scan s (c)"));
    CHECK(rows(db, "SELECT s.a FROM few JOIN s ON s.c = few.c ORDER BY 1") == std::vector<std::string>{"5", "7"});
    // A unit that is found by the rows before it, with a condition on the frame around.
    exec(db, "CREATE VIEW pairs AS SELECT a % 50 AS a, b, count(*) AS n FROM t GROUP BY a % 50, b; CREATE TABLE f(i int); INSERT INTO f VALUES (1), (2), (9)");
    exec(db, "CREATE VIEW keys AS SELECT a, b, count(*) AS n FROM t GROUP BY a, b");
    exec(db, "CREATE TABLE parts(a int NOT NULL, b int NOT NULL) PARTITION BY HASH (a); CREATE TABLE p0 PARTITION OF parts FOR VALUES WITH (MODULUS 2, REMAINDER 0); "
             "CREATE TABLE p1 PARTITION OF parts FOR VALUES WITH (MODULUS 2, REMAINDER 1); CREATE INDEX ON parts(a, b); INSERT INTO parts SELECT i % 50, i % 9 FROM generate_series(1, 600) i");
    exec(db, "CREATE VIEW of_parts AS SELECT a, b, count(*) AS n FROM parts GROUP BY a, b");
    exec(db, "CREATE VIEW some_parts AS SELECT DISTINCT a, b, a + b AS n FROM parts; CREATE VIEW more_parts AS SELECT a, b, 1 AS n FROM parts UNION ALL SELECT a, b, 2 FROM parts");
    for (const char* v: {"pairs", "keys", "of_parts", "some_parts", "more_parts"}) {
        for (const char* op: {"=", "<", ">="}) {
            const std::string q = std::format("SELECT o.a, z.* FROM t o, LATERAL (SELECT count(*), sum(v.n) FROM f JOIN {} v ON v.a = f.i WHERE v.b {} o.b) z WHERE o.a < 20 ORDER BY 1", v, op);
            INFO(plan(db, q));
            CHECK(rows(db, q) == rows(db, std::format("SELECT o.a, z.* FROM t o, LATERAL (SELECT count(*), sum(v.n) FROM f, {} v WHERE (v.a = f.i AND v.b {} o.b) OR random() < 0) z WHERE o.a < 20 ORDER BY 1", v, op)));
        }
    }
    // A frame's range is not one of the rows that are kept over its runs.
    const std::string q = "SELECT o.a, (SELECT count(*) FROM sums s WHERE s.a < o.a AND s.a > 590) FROM t o WHERE o.a > 580";
    INFO(plan(db, q));
    CHECK(has(plan(db, q), range));
    CHECK(rows(db, q) == rows(db, "SELECT a, greatest(a - 591, 0) FROM t WHERE a > 580"));
    // By a parameter, which is another in the next run.
    auto st = db.prepare("SELECT count(*) FROM sums WHERE a < $1");
    REQUIRE(st);
    for (const int64_t k: {5, 50, 0}) {
        REQUIRE(st->bind(1, Value::of_int(TypeId::int8, k)));
        REQUIRE(st->step());
        CHECK(*format(st->column(0)) == std::to_string(std::max<int64_t>(0, k - 1)));
        st->reset();
    }
}

TEST_CASE("sql plan conditions: the law", "[sql][plan_conditions][law]")
{
    auto db = three_tables();
    std::mt19937_64 rng(20261227);
    auto pick = [&](const std::vector<std::string>& v) { return v[rng() % v.size()]; };
    // Conditions over the relations named, a column of a relation or two.
    struct Rel {
        std::string text, name;
        std::vector<std::string> ints, texts;
    };
    const std::vector<Rel> rels = {
        {"t {}", "", {"id", "k"}, {"s"}}, {"u {}", "", {"id", "k"}, {"s"}}, {"v {}", "", {"id", "k"}, {"s"}},
        {"tu {}", "", {"id", "k", "uid", "uk"}, {"us"}}, {"vs {}", "", {"k", "n", "least"}, {}},
        {"(SELECT k, max(id) AS m FROM t GROUP BY k) {}", "", {"k", "m"}, {}},
        {"(SELECT t.id, u.s FROM t FULL JOIN u ON t.k = u.k WHERE t.id > 3) {}", "", {"id"}, {"s"}},
        {"(SELECT id, k, row_number() OVER (ORDER BY id, k) AS r FROM v) {}", "", {"id", "k", "r"}, {}},
        {"(SELECT id, s FROM u ORDER BY id LIMIT 7) {}", "", {"id"}, {"s"}},
        {"(SELECT DISTINCT id::bigint AS id, k::bigint AS k, s FROM t) {}", "", {"id", "k"}, {"s"}}, {"(SELECT id::bigint AS id, k, s FROM u) {}", "", {"id", "k"}, {"s"}},
        {"(SELECT id, k FROM t UNION SELECT id, k FROM v) {}", "", {"id", "k"}, {}}, {"(SELECT id::bigint AS id, s, count(*) AS n FROM u GROUP BY id, s) {}", "", {"id", "n"}, {"s"}}};
    std::function<std::string(const std::vector<Rel>&, int)> cond = [&](const std::vector<Rel>& in, int depth) -> std::string {
        auto number = [&]() {
            const Rel& r = in[rng() % in.size()];
            const std::string c = r.name + "." + pick(r.ints);
            switch (rng() % 9) {
                case 0: return c + " + 1";
                case 3: {
                    const Rel& other = in[rng() % in.size()];
                    return c + " + " + other.name + "." + pick(other.ints);
                }
                case 1: return "coalesce(" + c + ", 3)";
                case 2: return std::to_string(rng() % 9);
                default: return c;
            }
        };
        const auto op = [&] { return pick({"=", "=", "=", "<", ">", "<=", "<>"}); };
        switch (rng() % (depth > 0 ? 12 : 9)) {
            case 0: return number() + " IS NULL";
            case 1: return number() + " IS NOT NULL";
            case 2: return number() + " IN (1, 3, 5)";
            case 3: return number() + " NOT IN (2, 4)";
            case 4: {
                const Rel& r = in[rng() % in.size()];
                if (!r.texts.empty()) return r.name + "." + r.texts[0] + " " + op() + " 's2'";
                return number() + " " + op() + " " + number();
            }
            case 5: return number() + " IS DISTINCT FROM " + number();
            case 9: return "(" + cond(in, depth - 1) + " AND " + cond(in, depth - 1) + ")";
            case 10: return "(" + cond(in, depth - 1) + " OR " + cond(in, depth - 1) + ")";
            case 11: return "NOT " + cond(in, 0);
            default: return number() + " " + op() + " " + number();
        }
    };
    const int count = 3000;
    int kept = 0;
    for (int i = 0; i < count; i++) {
        // Relations joined from the left, or with a join of two on the right; ON's and WHERE's conditions free or held.
        std::vector<Rel> in;
        std::vector<std::string> free, tied;
        auto rel = [&]() {
            Rel r = rels[rng() % rels.size()];
            r.name = std::format("r{}", in.size());
            r.text = std::vformat(r.text, std::make_format_args(r.name));
            in.push_back(r);
            return r.text;
        };
        std::string text[2];
        auto put = [&](const std::string& s) { text[0] += s; text[1] += s; };
        auto put_cond = [&](const std::string& c) { text[0] += c; text[1] += held(c); };
        const char* kinds[] = {" LEFT JOIN ", " LEFT JOIN ", " RIGHT JOIN ", " FULL JOIN ", " JOIN "};
        put("SELECT * FROM " + rel());
        const int joins = 1 + int(rng() % 3);
        for (int j = 0; j < joins; j++) {
            put(kinds[rng() % 5]);
            const size_t from = in.size();
            const bool nested = rng() % 4 == 0;
            if (nested) {
                put("(" + rel() + kinds[rng() % 5] + rel() + " ON ");
                const std::vector<Rel> own(in.begin() + ptrdiff_t(from), in.end());
                const std::string key = own[0].name + "." + pick(own[0].ints) + " = " + own[1].name + "." + pick(own[1].ints);
                put(key);
                if (rng() % 2) {
                    put(" AND ");
                    put_cond(cond(own, 1));
                }
                put(")");
            }
            else put(rel());
            const Rel& l = in[rng() % from];
            const Rel& r = in[from + rng() % (in.size() - from)];
            // (FULL JOIN is only supported with conditions of equality: the key.)
            put(" ON " + l.name + "." + pick(l.ints) + " = " + r.name + "." + pick(r.ints));
            if (rng() % 2) {
                put(" AND ");
                put_cond(cond(in, 1));
            }
        }
        put(" WHERE ");
        put_cond(cond(in, 1));
        for (uint64_t more = rng() % 3; more > 0; more--) {
            put(" AND ");
            put_cond(cond(in, 1));
        }
        const auto a = rows(db, text[0]), b = rows(db, text[1]);
        INFO(text[0]);
        INFO("held: " << text[1]);
        REQUIRE(a == b);
        kept += !a.empty() && a[0].find("error") == std::string::npos;
    }
    INFO(kept);
    CHECK(kept > count / 4);
    // Subqueries of an outer row.
    int found = 0;
    for (int i = 0; i < count; i++) {
        std::vector<Rel> in;
        auto rel = [&](const char* name) {
            Rel r = rels[rng() % rels.size()];
            r.name = name;
            r.text = std::vformat(r.text, std::make_format_args(r.name));
            return r;
        };
        const Rel out = rel("o"), a = rel("a"), b = rel("b");
        std::string text[2];
        auto put = [&](const std::string& s) { text[0] += s; text[1] += s; };
        auto put_cond = [&](const std::string& c) { text[0] += c; text[1] += held(c); };
        const bool two = rng() % 2;
        const std::string from = two ? a.text + pick({" LEFT JOIN ", " JOIN ", " RIGHT JOIN "}) + b.text + " ON a." + pick(a.ints) + " = b." + pick(b.ints) : a.text;
        const std::vector<Rel> all = two ? std::vector<Rel>{out, a, b} : std::vector<Rel>{out, a};
        const std::string item = "a." + pick(a.ints);
        switch (rng() % 4) {
            case 0: put("SELECT * FROM " + out.text + " WHERE EXISTS (SELECT 1 FROM " + from + " WHERE "); break;
            case 1: put("SELECT * FROM " + out.text + " WHERE o." + pick(out.ints) + (rng() % 2 ? " IN" : " NOT IN") + " (SELECT " + item + " FROM " + from + " WHERE "); break;
            case 2: put("SELECT o.*, (SELECT count(*) FROM " + from + " WHERE "); break;
            default: put("SELECT * FROM " + out.text + pick({", LATERAL", " LEFT JOIN LATERAL"}) + " (SELECT sum(" + item + ") AS x FROM " + from + " WHERE "); break;
        }
        put_cond("a." + pick(a.ints) + " = o." + pick(out.ints));
        for (uint64_t more = rng() % 3; more > 0; more--) {
            put(" AND ");
            put_cond(cond(all, 1));
        }
        put(")");
        if (text[0].starts_with("SELECT o.*")) put(" FROM " + out.text);
        else if (has(text[0], "LEFT JOIN LATERAL")) put(" q ON true");
        else if (has(text[0], ", LATERAL")) put(" q");
        const auto x = rows(db, text[0]), y = rows(db, text[1]);
        INFO(text[0]);
        INFO("held: " << text[1]);
        REQUIRE(x == y);
        found += !x.empty() && x[0].find("error") == std::string::npos;
    }
    INFO(found);
    CHECK(found > count / 3);
}

// DISTINCT ON keeps the first row of a class: a condition on another column is asked of that row.
TEST_CASE("sql plan conditions: above DISTINCT ON", "[sql][plan_conditions]")
{
    auto db = memory();
    exec(db, "CREATE TABLE t(a int PRIMARY KEY, b int); INSERT INTO t SELECT i, i % 9 FROM generate_series(1, 600) i");
    const std::string last = "(SELECT DISTINCT ON (b) b, a FROM t ORDER BY b, a DESC) q";
    CHECK(rows(db, "SELECT * FROM " + last + " WHERE a = 300").empty());
    CHECK(rows(db, "SELECT * FROM " + last + " WHERE a = 600") == std::vector<std::string>{"6|600"});
    CHECK(rows(db, "SELECT * FROM " + last + " WHERE b = 3") == std::vector<std::string>{"3|597"});
    CHECK(rows(db, "SELECT x.i, q.b FROM generate_series(299, 301) x(i) LEFT JOIN " + last + " ON q.a = x.i ORDER BY 1") == std::vector<std::string>{"299|-", "300|-", "301|-"});
    // On its own column it goes down, and an index finds the class.
    const std::string q = "SELECT * FROM (SELECT DISTINCT ON (a) b, a FROM t ORDER BY a, b) q WHERE a = 300";
    INFO(plan(db, q));
    CHECK(has(plan(db, q), "Index Scan t (a)"));
    CHECK(rows(db, q) == std::vector<std::string>{"3|300"});
}
