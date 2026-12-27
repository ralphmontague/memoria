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

// Series 14, R9 (docs/datalog-views-review.md): which query of several levels an aggregate, a
// column and a WITH query belong to; whose a name of a joined UPDATE, DELETE or MERGE is, and which
// rows its expressions see. tests/pgdiff/inputs/query_levels.sql and dml_levels.sql have more,
// against PostgreSQL.

#include <memoria/sql/database.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::sql;

namespace {

// The rows, "a|b" each, by commas; an error: its SQLSTATE and message.
std::string rows(Database& db, const std::string& text)
{
    auto st = db.prepare(text);
    if (!st) return to_string(st.error());
    std::string out;
    while (true) {
        auto more = st->step();
        if (!more) return to_string(more.error());
        if (!*more) return out;
        if (!out.empty()) out += ", ";
        for (size_t i = 0; i < st->column_count(); i++) {
            const auto t = format(st->column(i));
            out += (i ? "|" : "") + (t ? std::string(*t) : std::string("null"));
        }
    }
}

struct Case {
    std::string query, rows;
};

void check(Database& db, const std::vector<Case>& cases)
{
    for (const auto& c: cases) {
        INFO(c.query);
        CHECK(rows(db, c.query) == c.rows);
    }
}

// An error with the state and the text.
void refused(Database& db, const std::string& query, const std::string& state, const std::string& text)
{
    const auto r = rows(db, query);
    INFO(query << ": " << r);
    CHECK(r.find(state) != std::string::npos);
    CHECK(r.find(text) != std::string::npos);
}

Database two_tables()
{
    auto db = Database::open();
    REQUIRE(db);
    auto r = db->exec("CREATE TABLE t(k int, v int); INSERT INTO t VALUES (1, 10), (2, 20), (3, 30);"
                      "CREATE TABLE u(x int, y int); INSERT INTO u VALUES (1, 1), (2, 2), (2, 5)");
    REQUIRE(r);
    return std::move(*db);
}

}   // namespace

TEST_CASE("sql levels: an aggregate is of the query its arguments' columns are of", "[sql][levels]")
{
    auto db = two_tables();
    check(db, {
        {"SELECT (SELECT max(t.k)) FROM t", "3"},
        {"SELECT (SELECT max(t.k) FROM u LIMIT 1) FROM t", "3"},
        {"SELECT (SELECT max(t.k) + max(x) FROM u) FROM t", "5"},
        {"SELECT (SELECT max(t.k + x) FROM u) FROM t ORDER BY 1", "3, 4, 5"},
        {"SELECT v % 20, (SELECT sum(t.k) + count(*) FROM u) FROM t GROUP BY v % 20 ORDER BY 1", "0|5, 10|7"},
        {"SELECT v % 20 FROM t GROUP BY v % 20 HAVING EXISTS (SELECT 1 FROM u WHERE x = sum(t.k)) ORDER BY 1", "0"},
        {"SELECT (SELECT max(x + sum(t.k)) FROM u) FROM t", "8"},
        {"SELECT (SELECT (SELECT sum(t.k) FROM u LIMIT 1) FROM u LIMIT 1) FROM t", "6"},
        {"SELECT (SELECT string_agg(t.k::text, ',' ORDER BY t.k DESC) FROM u LIMIT 1) FROM t", "3,2,1"},
        {"SELECT (SELECT percentile_cont(0.5) WITHIN GROUP (ORDER BY t.k) FROM u LIMIT 1) FROM t", "2"},
        {"SELECT (SELECT sum(t.k) FILTER (WHERE t.k > 1) FROM u LIMIT 1) FROM t", "5"},
        {"SELECT k, (SELECT grouping(t.k)) FROM t GROUP BY ROLLUP (k) ORDER BY 1", "1|0, 2|0, 3|0, null|1"},
        {"SELECT (WITH w AS (SELECT max(t.k) AS m) SELECT a.m + b.m + (SELECT m FROM w) FROM w a, w b) FROM t", "9"},
    });
    refused(db, "SELECT k FROM t WHERE k = (SELECT max(t.k))", "42803", "aggregate functions are not allowed in WHERE");
    refused(db, "SELECT * FROM t JOIN u ON x = (SELECT max(t.k))", "42803", "aggregate functions are not allowed in JOIN conditions");
    refused(db, "SELECT t.k, z.* FROM t, LATERAL (SELECT max(t.v) AS m) z", "42803", "not allowed in FROM clause of their own query level");
    refused(db, "SELECT k, (SELECT max(t.v)) FROM t", "42803", "must appear in the GROUP BY clause");
    refused(db, "SELECT max((SELECT max(t.k) FROM u LIMIT 1)) FROM t", "42803", "aggregate function calls cannot be nested");
    refused(db, "SELECT (SELECT percentile_cont(x) WITHIN GROUP (ORDER BY t.k) FROM u LIMIT 1) FROM t", "42803",
            "cannot contain a lower-level variable");
    refused(db, "UPDATE t SET v = v + (SELECT max(t.k))", "42803", "aggregate functions are not allowed in UPDATE");
}

TEST_CASE("sql levels: a WITH query that reads an outer column, read at any depth", "[sql][levels]")
{
    auto db = two_tables();
    check(db, {
        {"SELECT (WITH c AS (SELECT sum(u.x * t.k) s FROM u) SELECT (SELECT s FROM c)) FROM t ORDER BY k", "5, 10, 15"},
        {"SELECT (WITH c AS (SELECT generate_series(1, t.k) s FROM u) SELECT (SELECT count(s) FROM c)) FROM t ORDER BY k", "3, 6, 9"},
        {"SELECT (WITH c AS (SELECT u.x * t.k s FROM u) SELECT (SELECT (SELECT max(s) + b.x FROM c) FROM u b WHERE b.x = 1)) FROM t ORDER BY k",
         "3, 5, 7"},
        {"SELECT (WITH RECURSIVE c AS (SELECT t.k n UNION ALL SELECT n + 1 FROM c WHERE n < 2 * t.k) SELECT (SELECT sum(n) FROM c)) FROM t ORDER BY k",
         "3, 9, 18"},
        {"SELECT t.k, z.* FROM t, LATERAL (WITH c AS (SELECT t.k * x AS s FROM u) SELECT (SELECT max(s) FROM c), (SELECT min(s) FROM c)) z ORDER BY 1",
         "1|2|1, 2|4|2, 3|6|3"},
    });
}

TEST_CASE("sql levels: HAVING alone, LIMIT and frames of outer columns, FILTER of windows", "[sql][levels]")
{
    auto db = two_tables();
    check(db, {
        {"SELECT 1 FROM t HAVING true", "1"},
        {"SELECT 1 FROM t HAVING false", ""},
        {"SELECT (SELECT 7 FROM u HAVING t.k > 1) FROM t ORDER BY k", "null, 7, 7"},
        {"SELECT (SELECT count(*) FROM (SELECT 1 FROM u LIMIT t.k) z) FROM t ORDER BY k", "1, 2, 3"},
        {"SELECT (SELECT count(*) FROM (SELECT 1 FROM u OFFSET t.k) z) FROM t ORDER BY k", "2, 1, 0"},
        {"SELECT (SELECT sum(x) OVER (ORDER BY x, y ROWS t.k PRECEDING) FROM u ORDER BY 1 DESC LIMIT 1) FROM t ORDER BY k", "4, 5, 5"},
        {"SELECT x, y, count(*) FILTER (WHERE y > 1) OVER (ORDER BY x) FROM u ORDER BY 1, 2", "1|1|0, 2|2|2, 2|5|2"},
        {"SELECT x, y, array_agg(y) FILTER (WHERE y <> 2) OVER (ORDER BY y ROWS 1 PRECEDING) FROM u ORDER BY 1, 2", "1|1|{1}, 2|2|{1}, 2|5|{5}"},
    });
    refused(db, "SELECT k FROM t HAVING true", "42803", "must appear in the GROUP BY clause");
    refused(db, "SELECT x FROM u LIMIT x", "42P10", "argument of LIMIT must not contain variables");
    refused(db, "SELECT x FROM u LIMIT max(x)", "42803", "aggregate functions are not allowed in LIMIT");
    refused(db, "SELECT sum(x) OVER (ORDER BY x ROWS max(x) PRECEDING) FROM u", "42803", "not allowed in window ROWS");
    refused(db, "SELECT x, sum(count(*)) FILTER (WHERE count(*) > 1) OVER () FROM u GROUP BY x", "42803", "aggregate functions are not allowed in FILTER");
    refused(db, "SELECT row_number() FILTER (WHERE x > 1) OVER () FROM u", "0A000", "non-aggregate window functions");
    refused(db, "SELECT DISTINCT FROM u", "42601", "syntax error at or near \"FROM\"");
}

TEST_CASE("sql levels: a join whose LATERAL item reads an item before the join", "[sql][levels]")
{
    auto db = two_tables();
    check(db, {
        {"SELECT t.k, a.g, u.y FROM t, generate_series(1, t.k) a(g) LEFT JOIN u ON u.x = a.g WHERE t.k <> 2 ORDER BY 1, 2, 3",
         "1|1|1, 3|1|1, 3|2|2, 3|2|5, 3|3|null"},
        {"SELECT t.k, a.g, u.y FROM t, u RIGHT JOIN generate_series(1, t.k) a(g) ON u.x = a.g AND u.y < 5 WHERE t.k > 1 ORDER BY 1, 2, 3",
         "2|1|1, 2|2|2, 3|1|1, 3|2|2, 3|3|null"},
        {"SELECT t.k, a.g, c.x FROM t LEFT JOIN (generate_series(1, t.k) a(g) FULL JOIN u c ON c.x = a.g) ON a.g = t.k ORDER BY 1, 2, 3",
         "1|1|1, 2|2|2, 2|2|2, 3|3|null"},
        {"SELECT t.k, (SELECT sum(a.g * t.v) FROM u o, generate_series(1, o.x) a(g) LEFT JOIN u ON u.x = a.g AND u.y > t.k) FROM t ORDER BY 1",
         "1|110, 2|140, 3|210"},
    });
    refused(db, "SELECT 1 FROM t, u RIGHT JOIN LATERAL (SELECT u.x + t.k) a ON true", "42P10", "invalid reference to FROM-clause entry for table \"u\"");
}

TEST_CASE("sql levels: the printed text of a view is read again as the same query", "[sql][levels]")
{
    auto db = two_tables();
    const std::vector<std::string> queries = {
        "SELECT v % 20 AS g, (SELECT sum(t.k) + count(*) FROM u) AS s FROM t GROUP BY v % 20",
        "SELECT 0.01::numeric AS a, 2::int AS b, -(0.5::numeric) AS c, count(*) FROM t GROUP BY 1, 2, 3 ORDER BY 2, 1, 3",
        "SELECT (SELECT max(x) FROM u WHERE x < k) AS a, count(*) FROM t GROUP BY 1 ORDER BY 1",
        "SELECT DISTINCT (SELECT max(x) FROM u WHERE x < k) AS a FROM t ORDER BY 1",
        "SELECT k::text::varchar AS c, grouping(k::text::varchar) AS g FROM t GROUP BY ROLLUP (1)",
        "SELECT t.k, a.g, u.y FROM t, generate_series(1, t.k) a(g) LEFT JOIN u ON u.x = a.g",
        "SELECT k, true BETWEEN k IS DISTINCT FROM 2 AND (k > 1) AS b FROM t",
    };
    for (size_t i = 0; i < queries.size(); i++) {
        INFO(queries[i]);
        const std::string name = "v" + std::to_string(i);
        REQUIRE(db.exec("CREATE VIEW " + name + " AS " + queries[i]));
        const std::string text = rows(db, "SELECT pg_get_viewdef('" + name + "'::regclass)");
        INFO(text);
        const std::string again = "a" + std::to_string(i);
        const auto made = db.exec("CREATE VIEW " + again + " AS " + text);
        REQUIRE(made);
        CHECK(rows(db, "(TABLE " + name + " EXCEPT ALL TABLE " + again + ") UNION ALL (TABLE " + again + " EXCEPT ALL TABLE " + name + ")") == "");
        CHECK(rows(db, "SELECT count(*) > 0 FROM " + again) == "t");
    }
}

TEST_CASE("sql levels: a lower bound of BETWEEN and a DEFAULT may be an IS DISTINCT FROM", "[sql][levels]")
{
    auto db = two_tables();
    check(db, {
        {"SELECT true BETWEEN 7 IS NOT DISTINCT FROM 300 AND true", "t"},
        {"SELECT 2 BETWEEN 1 AND 3 IS NOT DISTINCT FROM true", "t"},
        {"CREATE TABLE d(a bool DEFAULT 1 IS DISTINCT FROM 2, b bool DEFAULT 1 > 2 NOT NULL)", ""},
        {"INSERT INTO d DEFAULT VALUES RETURNING *", "t|f"},
    });
}

TEST_CASE("sql levels: the names of UPDATE's FROM, DELETE's USING and MERGE's source", "[sql][levels]")
{
    auto db = two_tables();
    REQUIRE(db.exec("CREATE TABLE a(kk int, arr int[], w int); INSERT INTO a VALUES (1, '{1,2}', 7), (2, '{3}', 8);"
                    "CREATE TABLE g(k int, arr int[]); INSERT INTO g VALUES (1, '{5}')"));
    check(db, {
        // not qualified, in a subquery, a window, a LIMIT
        {"UPDATE t z SET v = (SELECT count(*) FROM u WHERE x < w) FROM a q WHERE z.k = kk RETURNING *", "1|3|1|{1,2}|7, 2|3|2|{3}|8"},
        {"UPDATE t z SET v = (SELECT sum(x) OVER (ORDER BY x, y ROWS q.kk PRECEDING) FROM u ORDER BY 1 DESC LIMIT 1) FROM a q WHERE z.k = kk RETURNING v", "4, 5"},
        {"DELETE FROM t z USING a q WHERE EXISTS (SELECT 1 FROM u WHERE x = kk AND k = 77)", ""},
        // the target's element, not FROM's column of the same name
        {"UPDATE g SET arr[2] = w FROM a WHERE g.k = kk RETURNING g.*", "1|{5,7}"},
        // whole rows, stars, two columns of one name
        {"UPDATE t z SET v = 1 FROM a q WHERE z.k = kk RETURNING z, q, (SELECT q)", "(1,1)|(1,\"{1,2}\",7)|(1,\"{1,2}\",7), (2,1)|(2,{3},8)|(2,{3},8)"},
        {"UPDATE t z SET v = 2 FROM (SELECT 1 AS x, 2 AS x) q WHERE k = 1 RETURNING *", "1|2|1|2"},
        {"MERGE INTO t z USING a y ON z.k = kk WHEN MATCHED THEN UPDATE SET v = (SELECT count(*) FROM u WHERE x < w) RETURNING merge_action(), y, z.*",
         "UPDATE|(1,\"{1,2}\",7)|1|3, UPDATE|(2,{3},8)|2|3"},
        {"MERGE INTO t z USING a y ON z.k = kk WHEN MATCHED THEN DO NOTHING RETURNING *", ""},
    });
    refused(db, "UPDATE t z SET v = k FROM t q WHERE z.k = q.k", "42702", "\"k\" is ambiguous");
    refused(db, "UPDATE t z SET v = 3 FROM u z", "42712", "table name \"z\" specified more than once");
    refused(db, "MERGE INTO t z USING a y ON z.k = kk WHEN MATCHED THEN DO NOTHING RETURNING zz", "42703", "column \"zz\" does not exist");
}

TEST_CASE("sql levels: a MERGE's and an ON CONFLICT's expressions read the rows before the statement", "[sql][levels]")
{
    auto db = two_tables();
    REQUIRE(db.exec("CREATE TABLE p(k int PRIMARY KEY, a int); INSERT INTO p VALUES (1, 1), (2, 2), (3, 3);"
                    "CREATE VIEW vp AS SELECT * FROM p"));
    check(db, {
        {"MERGE INTO p z USING (VALUES (1), (2), (3), (4)) y(i) ON z.k = y.i WHEN MATCHED AND z.k = 1 THEN DELETE"
         " WHEN MATCHED THEN UPDATE SET a = (SELECT count(*) FROM p) WHEN NOT MATCHED THEN INSERT VALUES (y.i, (SELECT sum(a) FROM vp))"
         " RETURNING merge_action(), z.k, z.a, (SELECT count(*) FROM p), (SELECT sum(a) FROM vp)",
         "DELETE|1|1|3|6, UPDATE|2|3|3|6, UPDATE|3|3|3|6, INSERT|4|6|3|6"},
        {"INSERT INTO p AS z VALUES (2, 100), (3, 100), (9, 9) ON CONFLICT (k) DO UPDATE SET a = (SELECT sum(q.a) FROM p q) + excluded.a"
         " RETURNING z.*, (SELECT count(*) FROM p)", "2|112|3, 3|112|3, 9|9|3"},
        {"WITH w AS (INSERT INTO p VALUES (50, 1) RETURNING k) INSERT INTO p VALUES (2, 0), (51, 0) ON CONFLICT (k)"
         " DO UPDATE SET a = (SELECT count(*) FROM p) RETURNING *, (SELECT count(*) FROM p)", "2|4|4, 51|0|4"},
        {"WITH d AS (DELETE FROM vp WHERE k > 9 RETURNING k) SELECT k, (SELECT count(*) FROM p) FROM d ORDER BY 1", "50|6, 51|6"},
    });
}

TEST_CASE("sql levels: a MERGE's action takes no row that another of its actions made", "[sql][levels]")
{
    auto db = two_tables();
    // No unique key: the row that the first action moves to a key of the second's.
    check(db, {
        {"MERGE INTO t z USING (VALUES (1), (2), (3)) y(i) ON z.k = y.i WHEN MATCHED AND z.k = 1 THEN UPDATE SET k = 3, v = 30"
         " WHEN MATCHED AND z.k = 3 THEN DELETE RETURNING merge_action(), z.*", "UPDATE|3|30, DELETE|3|30"},
        {"SELECT * FROM t ORDER BY k", "2|20, 3|30"},
    });
    // Foreign keys are checked and AFTER triggers run when every action has written.
    REQUIRE(db.exec("CREATE TABLE s(id int PRIMARY KEY, up int REFERENCES s, a int); INSERT INTO s VALUES (1, NULL, 0), (2, 1, 0);"
                    "CREATE TABLE l(n serial, t text);"
                    "CREATE FUNCTION lf() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN INSERT INTO l(t) VALUES (TG_OP || (SELECT count(*) FROM s)); RETURN NULL; END $$;"
                    "CREATE TRIGGER l1 AFTER INSERT OR DELETE OR UPDATE ON s FOR EACH ROW EXECUTE FUNCTION lf();"
                    "CREATE TRIGGER l2 AFTER INSERT OR DELETE OR UPDATE ON s FOR EACH STATEMENT EXECUTE FUNCTION lf()"));
    check(db, {
        {"MERGE INTO s z USING (VALUES (1), (2), (5), (6)) y(i) ON z.id = y.i WHEN MATCHED AND z.id = 1 THEN DELETE"
         " WHEN MATCHED THEN UPDATE SET up = 5 WHEN NOT MATCHED THEN INSERT VALUES (y.i, 6)", ""},
        {"SELECT * FROM s ORDER BY id", "2|5|0, 5|6|null, 6|6|null"},
        {"SELECT string_agg(t, ' ' ORDER BY n) FROM l", "DELETE3 UPDATE3 INSERT3 INSERT3 DELETE3 UPDATE3 INSERT3"},
    });
    refused(db, "MERGE INTO s z USING (VALUES (2), (6)) y(i) ON z.id = y.i WHEN MATCHED AND z.id = 6 THEN DELETE WHEN MATCHED THEN UPDATE SET a = 1",
            "23503", "violates foreign key constraint");
}
