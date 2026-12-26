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

// Datalog programs as views (docs/sql-datalog-views-design.md, V-a). The laws:
//  - V1: a view gives its program's rows, computed or refreshed;
//  - V5: its text, made again from the names there are now, makes the same view;
//  - a program that no longer fits its tables is found by the statement that would make it so.
// Soufflé's corpus as views: tests/datalog/as_views.py.

#include <memoria/sql/database.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <vector>
#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;

namespace {

// The rows, cells by ',', rows by ' ', sorted by the query or as they come.
std::string rows(Database& db, const std::string& text)
{
    auto st = db.prepare(text);
    if (!st) return std::string(sqlstate(st.error())) + ": " + sql_message(st.error());
    std::string r;
    while (true) {
        auto more = st->step();
        if (!more) return std::string(sqlstate(more.error())) + ": " + sql_message(more.error());
        if (!*more) return r;
        if (!r.empty()) r += ' ';
        for (int c = 0; c < int(st->column_count()); c++) r += (c ? "," : "") + format(st->column(c)).value_or("NULL");
    }
}

struct Refused {
    std::string state, message, hint;
    std::string at;     // the text from the error's place on
};

Refused refused(Database& db, const std::string& text)
{
    auto r = db.exec(text);
    if (r) {
        FAIL("taken: " + text);
    }
    const int pos = sql_position(r.error());
    return {std::string(sqlstate(r.error())), sql_message(r.error()), sql_hint(r.error()),
            pos ? text.substr(size_t(pos - 1), 12) : std::string()};
}

void exec(Database& db, const std::string& text)
{
    auto r = db.exec(text);
    if (!r) {
        FAIL(text + ": " + to_string(r.error()));
    }
}

std::string viewdef(Database& db, std::string_view name)
{
    return rows(db, std::format("SELECT pg_get_viewdef('{}'::regclass)", name));
}

struct TempFile {
    std::string path = (std::filesystem::temp_directory_path() / std::format("memoria_datalog_views_{}.db", ::getpid())).string();
    TempFile() { std::filesystem::remove(path); }
    ~TempFile() { std::filesystem::remove(path); }
};

const char* const Reach = "DATALOG $$\n"
                          "    .table roads(a, b)          // the edges\n"
                          "    .decl reach(a: number, b: number)\n"
                          "    .output reach\n"
                          "    reach(a, b) :- roads(a, b).\n"
                          "    reach(a, c) :- reach(a, b), roads(b, c).\n"
                          "$$";

}   // namespace

TEST_CASE("datalog views: a program is a query, computed or materialized", "[sql][datalog-views]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE roads(a int NOT NULL, b bigint NOT NULL, note text)");
    exec(*db, "INSERT INTO roads VALUES (1, 2, 'x'), (2, 3, NULL), (2, 3, 'x'), (3, 4, 'it''s')");
    exec(*db, std::format("CREATE VIEW reach AS {}", Reach));
    exec(*db, std::format("CREATE MATERIALIZED VIEW reach_m(\"From\", till) AS {}", Reach));
    const std::string closure = "1,2 1,3 1,4 2,3 2,4 3,4";
    CHECK(rows(*db, "SELECT * FROM reach ORDER BY a, b") == closure);
    CHECK(rows(*db, "SELECT \"From\", till FROM reach_m ORDER BY 1, 2") == closure);
    CHECK(rows(*db, std::format("{} ORDER BY a, b", Reach)) == closure);
    CHECK(rows(*db, std::format("WITH r AS ({}) SELECT b FROM r WHERE a = 2 ORDER BY b", Reach)) == "3 4");
    // Read twice in a statement, joined with a table, in a subquery with an outer row.
    CHECK(rows(*db, "SELECT count(*) FROM reach x, reach y WHERE x.b = y.a") == "4");
    CHECK(rows(*db, "SELECT DISTINCT r.a, (SELECT count(*) FROM reach WHERE reach.a = r.a) FROM roads r ORDER BY 1") == "1,3 2,2 3,1");
    CHECK(rows(*db, "SELECT pg_typeof(a), pg_typeof(b) FROM reach LIMIT 1") == "bigint,bigint");

    // What it reads changes: the view follows, the materialized one at its REFRESH.
    exec(*db, "INSERT INTO roads VALUES (4, 5, NULL)");
    CHECK(rows(*db, "SELECT count(*) FROM reach") == "10");
    CHECK(rows(*db, "SELECT count(*) FROM reach_m") == "6");
    exec(*db, "REFRESH MATERIALIZED VIEW reach_m");
    CHECK(rows(*db, "SELECT count(*) FROM reach_m") == "10");

    // Views over views, in both languages and directions.
    exec(*db, "CREATE VIEW far AS SELECT a, max(b) AS b FROM reach GROUP BY a");
    exec(*db, "CREATE VIEW ends AS DATALOG $$ .table far(a not null, b or 0) .table reach_m(\"From\" as x, till)\n"
              ".decl ends(b: number, n: number) .output ends ends(b, n) :- far(_, b), n = count : { reach_m(_, b) }. $$");
    CHECK(rows(*db, "SELECT * FROM ends") == "5,4");

    // Texts, floats, NULLs by each word.
    CHECK(rows(*db, "DATALOG '.table roads(a, note or \"it''s none\") .decl n(x: symbol, c: number) .output n "
                    "n(x, c) :- roads(_, x), c = count : { roads(_, x) }.' AS (word, times) ORDER BY 1")
          == "it's,1 it's none,2 x,2");
    CHECK(rows(*db, "DATALOG $$.table roads(a, note not null) .decl n(a: number, x: symbol) .output n n(a, x) :- roads(a, x).$$ ORDER BY a, x")
          == "1,x 2,x 3,it's");
    CHECK(rows(*db, "DATALOG $$.decl f(x: float, y: symbol) .output f f(1.5, \"$$\"). f(0.25, cat(\"a\", \"\\n\")).$$ ORDER BY x").starts_with("42601"));   // $$ ends it
    CHECK(rows(*db, "DATALOG $f$.decl f(x: float, y: symbol) .output f f(1.5, \"$$\"). f(0.25, cat(\"a\", \"b\")).$f$ ORDER BY x") == "0.25,ab 1.5,$$");
    // A program without a table, and one without a row.
    CHECK(rows(*db, "DATALOG $$.decl one(x: number) .output one one(1).$$") == "1");
    CHECK(rows(*db, "DATALOG $$.decl one(x: number) .output one one(x) :- x = 1, x = 2.$$") == "");
    // `datalog` is a name as before.
    CHECK(rows(*db, "SELECT datalog.datalog FROM (SELECT 7 AS datalog) datalog") == "7");
}

TEST_CASE("datalog views: names are SQL's, and are written again as they are now", "[sql][datalog-views]")
{
    TempFile file;
    {
        auto db = Database::open(file.path);
        REQUIRE(db);
        exec(*db, "CREATE SCHEMA crm");
        exec(*db, "CREATE TABLE crm.orders(id int NOT NULL, customer text, \"Closed At\" int, wide text)");
        exec(*db, "INSERT INTO crm.orders VALUES (1, 'ann', 10, 'w'), (2, 'bob', NULL, 'w'), (3, NULL, 30, 'w')");
        exec(*db, "CREATE VIEW closed AS DATALOG $$\n"
                  ".table crm.orders as orders(id, customer as who or \"-\", \"Closed At\" not null)   // closed ones\n"
                  ".decl closed(id: number, who: symbol) .output closed\n"
                  "closed(i, w) :- orders(i, w, _). $$");
        CHECK(rows(*db, "SELECT * FROM closed ORDER BY 1") == "1,ann 3,-");
        exec(*db, "ALTER TABLE crm.orders RENAME customer TO client");
        exec(*db, "ALTER TABLE crm.orders RENAME id TO \"Order\"");
        exec(*db, "ALTER TABLE crm.orders RENAME \"Closed At\" TO closed_at");
        exec(*db, "ALTER TABLE crm.orders DROP COLUMN wide");
        exec(*db, "ALTER TABLE crm.orders RENAME TO sales");
        CHECK(viewdef(*db, "closed") == "DATALOG $$\n"
              ".table crm.sales as orders(\"Order\" as id, client as who or \"-\", closed_at as \"Closed At\" not null)   // closed ones\n"
              ".decl closed(id: number, who: symbol) .output closed\n"
              "closed(i, w) :- orders(i, w, _). $$;");
        CHECK(rows(*db, "SELECT * FROM closed ORDER BY 1") == "1,ann 3,-");
        // A text with $$ in it is written as a constant.
        exec(*db, "CREATE VIEW dollars(d) AS DATALOG '.decl d(x: symbol) .output d d(\"$$ it''s\").'");
        CHECK(viewdef(*db, "dollars") == "DATALOG '.decl d(x: symbol) .output d d(\"$$ it''s\").' AS (d);");
        CHECK(rows(*db, "SELECT d FROM dollars") == "$$ it's");
        // A tag of its own, here and in a view of SQL's.
        exec(*db, "CREATE VIEW tagged AS DATALOG $dl$.decl d(x: symbol) .output d d(\"$$\").$dl$");
        CHECK(viewdef(*db, "tagged") == "DATALOG '.decl d(x: symbol) .output d d(\"$$\").';");
        exec(*db, "CREATE VIEW tagged_sql AS SELECT $q$a$q$ AS x");
        CHECK(rows(*db, "SELECT tagged.x, tagged_sql.x FROM tagged, tagged_sql") == "$$,a");
    }
    // The store is opened again, and the text makes the same view.
    auto db = Database::open(file.path);
    REQUIRE(db);
    CHECK(rows(*db, "SELECT * FROM closed ORDER BY 1") == "1,ann 3,-");
    const std::string def = viewdef(*db, "closed");
    exec(*db, "CREATE VIEW again AS " + def);
    CHECK(viewdef(*db, "again") == def);
    CHECK(rows(*db, "SELECT * FROM again ORDER BY 1") == "1,ann 3,-");
}

TEST_CASE("datalog views: what they count on is kept", "[sql][datalog-views]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE roads(a int PRIMARY KEY, b int NOT NULL, c int DEFAULT 0)");
    exec(*db, std::format("CREATE VIEW reach AS {}", Reach));
    exec(*db, "CREATE MATERIALIZED VIEW up AS DATALOG $$ .table reach(a, b) .decl up(a: number) .output up up(a) :- reach(a, b), a < b. $$");
    exec(*db, "INSERT INTO roads VALUES (1, 2), (2, 3)");

    for (const char* gone: {"ALTER TABLE roads ALTER b DROP NOT NULL", "ALTER TABLE roads ALTER COLUMN b DROP NOT NULL, ADD d int"}) {
        const auto r = refused(*db, gone);
        CHECK(r.state == "2BP01");
        CHECK(r.message == "cannot drop NOT NULL of column \"b\" of table \"roads\" because view reach counts on it");
    }
    CHECK(refused(*db, "ALTER TABLE roads DROP COLUMN b").state == "2BP01");
    CHECK(refused(*db, "DROP TABLE roads").state == "2BP01");
    CHECK(refused(*db, "DROP VIEW reach").state == "2BP01");
    CHECK(refused(*db, "ALTER TABLE roads ALTER b TYPE text").state != "00000");
    // A query in the place of a program: its columns may be NULL.
    CHECK(refused(*db, "CREATE OR REPLACE VIEW reach AS SELECT a::int8, b::int8 FROM roads").message
          == "cannot replace the Datalog program of view \"reach\" by an SQL query, whose columns may be NULL, because materialized view up counts on it");
    exec(*db, "CREATE OR REPLACE VIEW reach AS DATALOG $$ .table roads(b, a) .decl r(a: number, b: number, c: number) .output r r(a, b, a + b) :- roads(b, a). $$");
    CHECK(rows(*db, "SELECT * FROM reach ORDER BY 1") == "1,2,3 2,3,5");
    // Those that no program reads are as they were.
    exec(*db, "ALTER TABLE roads ALTER c SET NOT NULL, ALTER c DROP NOT NULL");
    CHECK(rows(*db, "SELECT b FROM roads WHERE a = 1") == "2");

    // Rights are the owner's, a transaction's view is its own.
    exec(*db, "BEGIN");
    exec(*db, "INSERT INTO roads VALUES (3, 4)");
    CHECK(rows(*db, "SELECT count(*) FROM reach") == "3");
    exec(*db, "ROLLBACK");
    CHECK(rows(*db, "SELECT count(*) FROM reach") == "2");

    exec(*db, "DROP TABLE roads CASCADE");
    CHECK(rows(*db, "SELECT count(*) FROM pg_class WHERE relname IN ('reach', 'up')") == "0");
}

TEST_CASE("datalog views: each error has its code and its place", "[sql][datalog-views]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(a int NOT NULL, n text, d interval NOT NULL, x jsonb)");
    exec(*db, "CREATE VIEW plain AS SELECT a FROM t");
    struct Case {
        const char* text;
        const char* state;
        const char* at;         // the text from its place on begins so
        const char* message;    // is in it
    };
    const Case cases[] = {
        {".decl r(x: number) .output r r(1) :- .", "42601", ":-", "syntax error"},
        {".table t(a) .decl r(x: number) .output r r(x) :- tt(x).", "42P01", "tt(x).", "relation 'tt' is not declared"},
        {".table t(a) .decl r(x: number) .output r r(y) :- t(x).", "42P10", "y) :- t(x)", "not grounded"},
        {".table t(a) .decl r(x: number) .output r r(x) :- t(x), !r(x).", "42P19", "r(x)", "through a negation or an aggregate"},
        {".table t(a) .decl r(x: symbol) .output r r(x) :- t(x).", "42804", "x) :- t(x)", "variable x is a number"},
        {".table nope(a) .decl r(x: number) .output r r(x) :- nope(x).", "42P01", "nope(a)", "relation \"nope\" does not exist"},
        {".table s.t(a) .decl r(x: number) .output r r(x) :- t(x).", "42P01", "s.t(a)", "does not exist"},
        {".table t(a, nope) .decl r(x: number) .output r r(x) :- t(x, _).", "42703", "nope)", "column \"nope\" does not exist"},
        {".table t(d) .decl r(x: number) .output r r(x) :- t(x).", "0A000", "d)", "column \"d\" of \"t\" is interval"},
        {".table t(x) .decl r(x: number) .output r r(x) :- t(x).", "0A000", "x)", "is jsonb"},
        {".table t(n) .decl r(x: symbol) .output r r(x) :- t(x).", "42P16", "n)", "column \"n\" of \"t\" may be NULL"},
        {".table plain(a) .decl r(x: number) .output r r(x) :- plain(x).", "42P16", "a)", "column \"a\" of \"plain\" may be NULL"},
        {".table t(a or \"x\") .decl r(x: number) .output r r(x) :- t(x).", "22P02", "\"x\"", "integer"},
        {".decl e(x: number) event .decl r(x: number) .output r r(x) :- e(x).", "0A000", "", ""},
        {".decl r(x: number) .input r .output r", "0A000", "", ""},
        {".decl r(x: number) .output r .output s .decl s(x: number) r(1). s(1).", "42P16", "", ""},
        {".decl r(x: number) r(1).", "42P16", "", ""},
        {".decl r(x: unsigned) .output r r(1).", "42P16", "", ""},
        {"#define T1 t\n#define Z zz\n.table T1(a) .decl r(x: number) .output r\nr(x) :- T1(x),\n   Z(x).", "42P01", "Z(x).", "relation 'zz' is not declared"},
    };
    for (const Case& c: cases) {
        INFO(c.text);
        const auto r = refused(*db, std::format("CREATE VIEW v AS DATALOG $${}$$", c.text));
        CHECK(r.state == c.state);
        CHECK(r.at.starts_with(std::string_view(c.at).substr(0, 12)));
        CHECK(r.message.find(c.message) != std::string::npos);
    }
    // Quoted, the place is that of the statement; with escapes, that of the constant.
    CHECK(refused(*db, "CREATE VIEW v AS DATALOG '.decl r(x: symbol) .output r r(\"it''s\"). r(y).'").at == "y).'");
    CHECK(refused(*db, "CREATE VIEW v AS DATALOG E'.decl r(x: number)\\n.output r r(y).'").at == "E'.decl r(x:");
    CHECK(refused(*db, "CREATE VIEW v AS DATALOG $$.decl r(x: number) .output r r(1).$$ WITH CHECK OPTION").state == "0A000");
    exec(*db, "CREATE VIEW v AS DATALOG $$.decl r(x: number) .output r r(1).$$");
    CHECK(refused(*db, "INSERT INTO v VALUES (1)").state == "55000");
    CHECK(refused(*db, "SELECT * FROM v FOR UPDATE").state == "0A000");
}

TEST_CASE("datalog views: SQL's types in a program", "[sql][datalog-views]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(id int NOT NULL, d date NOT NULL, tm time NOT NULL, ts timestamp NOT NULL, tz timestamptz NOT NULL, yes boolean NOT NULL, "
              "m numeric(10, 2) NOT NULL, u uuid NOT NULL, j jsonb NOT NULL)");
    exec(*db, "INSERT INTO t VALUES (1, '2026-01-31', '10:00', '2026-01-31 10:00', '2026-01-31 10:00+00', true, 1.50, 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11', '1'), "
              "(2, '2026-02-01', '10:00:01.5', '2026-02-01', '2026-02-01 10:00+00', false, 100, 'b0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11', '1'), "
              "(3, '-infinity', '24:00', 'infinity', '-infinity', true, 0.00, '00000000-0000-0000-0000-000000000000', '1')");
    // Each is what it was: as a query, as a view that is kept, and in an SQL view that is kept.
    const std::string all = "DATALOG $$.table t(id, d, tm, ts, tz, yes, m, u) .decl r(id: number, d: date, tm: time, ts: timestamp, tz: timestamptz, yes: boolean, m: numeric, u: uuid) "
                            ".output r r(i, d, tm, ts, tz, y, m, u) :- t(i, d, tm, ts, tz, y, m, u).$$";
    exec(*db, "CREATE MATERIALIZED VIEW kept WITH (incremental = true) AS " + all);
    exec(*db, "CREATE MATERIALIZED VIEW over WITH (incremental = true) AS SELECT id + 0 AS id, d, tm, ts, tz, yes, m, u FROM (" + all + ") x");
    const std::string plain = rows(*db, "SELECT id, d, tm, ts, tz, yes, trim_scale(m), u FROM t ORDER BY id");
    CHECK(plain.starts_with("1,2026-01-31,10:00:00,2026-01-31 10:00:00,2026-01-31 10:00:00+00,t,1.5,a0eebc99"));
    CHECK(rows(*db, "SELECT * FROM (" + all + ") x ORDER BY id") == plain);
    CHECK(rows(*db, "SELECT * FROM kept ORDER BY id") == plain);
    CHECK(rows(*db, "SELECT * FROM over ORDER BY id") == plain);
    CHECK(rows(*db, "SELECT pg_typeof(d), pg_typeof(tm), pg_typeof(ts), pg_typeof(tz), pg_typeof(yes), pg_typeof(m), pg_typeof(u) FROM kept LIMIT 1")
          == "date,time without time zone,timestamp without time zone,timestamp with time zone,boolean,numeric,uuid");

    const auto run = [&](const std::string& rules, const std::string& out) {
        return rows(*db, std::format("SELECT * FROM (DATALOG $$.table t(id, d, tm, ts, tz, yes, m, u) .decl r({}) .output r {}$$) x ORDER BY 1", out, rules));
    };
    // Constants are written as SQL has them. Equal values are one.
    CHECK(run("r(i) :- t(i, _, _, _, _, \"true\", \"1.500\", _).", "i: number") == "1");
    CHECK(run("r(i) :- t(i, d, _, _, _, _, _, u), d >= \"2026-02-01\", u != \"A0EEBC99-9C0B-4EF8-BB6D-6BB9BD380A11\".", "i: number") == "2");
    CHECK(run("r(i) :- t(i, _, _, _, z, _, _, _), z = \"2026-01-31 13:00:00+03\".", "i: number") == "1");
    CHECK(run("r(\"2.50\", \"yes\"). r(m, y) :- t(_, _, _, _, _, y, m, _), m != \"0\".", "m: numeric, y: boolean") == "1.5,t 2.5,t 100,f");
    // Days and microseconds.
    CHECK(run("r(d + 1, e - d) :- t(1, d, _, _, _, _, _, _), t(2, e, _, _, _, _, _, _).", "d: date, n: number") == "2026-02-01,1");
    CHECK(run("r(a + 60000000, b - a) :- t(1, _, _, a, _, _, _, _), t(2, _, _, b, _, _, _, _).", "d: timestamp, n: number") == "2026-01-31 10:01:00,50400000000");
    CHECK(run("r(x, y) :- x = max a : { t(_, a, _, _, _, _, _, _) }, y = min b : { t(_, _, b, _, _, _, _, _) }.", "d: date, t: time") == "2026-02-01,10:00:00");
    CHECK(run("r(n) :- n = count : { t(_, _, _, _, _, \"true\", _, _) }.", "n: number") == "2");

    // What is not meant is said.
    const auto wrong = [&](const std::string& rules, const std::string& out = "i: number") {
        return refused(*db, std::format("SELECT * FROM (DATALOG $$.table t(id, d, tm, ts, tz, yes, m, u) .decl r({}) .output r {}$$) x", out, rules));
    };
    auto e = wrong("r(d) :- t(_, d, _, _, _, _, _, _).");
    CHECK(e.state == "42804");
    CHECK(e.message == "variable d is a date here and a number, float or symbol elsewhere");
    CHECK(e.at.starts_with("d, _"));
    e = wrong("r(1) :- t(_, 5, _, _, _, _, _, _).");
    CHECK(e.message == "5 is a number, not a date");
    CHECK(e.hint == "Write it as \"2026-12-31\".");
    CHECK(e.at.starts_with("5, _"));
    e = wrong("r(1) :- t(_, \"tomorrow\", _, _, _, _, _, _).");
    CHECK(e.state == "22007");
    CHECK(e.message == "\"tomorrow\" is not a date that says the same in every session and at any time");
    CHECK(wrong("r(1) :- t(_, _, _, _, z, _, _, _), z > \"2026-01-01 10:00\".").hint == "Write it as \"2026-12-31 23:59:59+00\".");
    CHECK(wrong("r(1) :- t(_, \"2026-02-30\", _, _, _, _, _, _).").state == "22008");
    CHECK(wrong("r(1) :- t(_, _, _, _, _, _, _, \"what\").").message == "invalid input syntax for type uuid: \"what\"");
    e = wrong("r(1) :- t(_, _, _, _, _, _, m, _), m > \"1\".");
    CHECK(e.message == "'>' takes no value that is a numeric");
    CHECK(e.hint == "A program only compares such values by = and !=. Compute anything else in an SQL view, and name the view in .table.");
    CHECK(wrong("r(strlen(u)) :- t(_, _, _, _, _, _, _, u).").message == "'strlen' takes no value that is a uuid");
    CHECK(wrong("r(d * 2) :- t(_, d, _, _, _, _, _, _).").message == "'*' takes no value that is a date");
    CHECK(wrong("r(d + e) :- t(_, d, _, _, _, _, _, _), t(_, e, _, _, _, _, _, _).").message == "'+' takes no value that is a date");
    CHECK(wrong("r(n) :- n = sum x : { t(_, _, _, _, _, x, _, _) }.").message == "'sum' takes no value that is a boolean");
    CHECK(wrong("r(i) :- t(i, d, _, x, _, _, _, _), d < x.").message == "variable d is a date, not a timestamp");
    CHECK(wrong(".type R = [d: date] r(1).").message == "field 'd' of a record is a date, and a record can have numbers, floats, symbols and records only");
    CHECK(wrong(".type D = number | date r(1).").message == "union type 'D' mixes a type of Datalog's own and date");
    e = refused(*db, "SELECT * FROM (DATALOG $$.table t(j) .decl r(j: symbol) .output r r(j) :- t(j).$$) x");
    CHECK(e.message == "column \"j\" of \"t\" is jsonb, which a Datalog program cannot read yet");
    CHECK(e.at.starts_with("j) .decl"));
    // `or`'s value too, and a program's own type of the name comes first.
    exec(*db, "CREATE TABLE n(d date, m numeric)");
    exec(*db, "INSERT INTO n VALUES (NULL, NULL), ('2026-01-01', 1.10)");
    CHECK(rows(*db, "SELECT * FROM (DATALOG $$.table n(d or \"epoch\", m or \"7.0\") .decl r(d: date, m: numeric) .output r r(d, m) :- n(d, m).$$) x ORDER BY 1")
          == "1970-01-01,7 2026-01-01,1.1");
    CHECK(refused(*db, "SELECT * FROM (DATALOG $$.table n(d or \"now\") .decl r(d: date) .output r r(d) :- n(d).$$) x").state == "22007");
    CHECK(rows(*db, "SELECT * FROM (DATALOG $$.type date <: symbol .decl r(d: date) .output r r(\"x\").$$) x") == "x");
}

TEST_CASE("datalog views: a recursion without an end is stopped", "[sql][datalog-views]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE VIEW up AS DATALOG $$ .decl n(x: number) .output n n(1). n(x + 1) :- n(x). $$");
    exec(*db, "CREATE TABLE big(a int NOT NULL)");
    exec(*db, "INSERT INTO big SELECT g FROM generate_series(1, 5000) g");
    exec(*db, "CREATE VIEW pairs AS DATALOG $$ .table big(a) .decl p(x: number) .output p p(x + y + z) :- big(x), big(y), big(z). $$");
    exec(*db, "SET statement_timeout = '200ms'");
    for (const char* q: {"SELECT count(*) FROM up", "SELECT count(*) FROM pairs"}) {
        const auto from = std::chrono::steady_clock::now();
        CHECK(rows(*db, q).starts_with("57014"));
        CHECK(std::chrono::steady_clock::now() - from < std::chrono::seconds(5));
    }
}
