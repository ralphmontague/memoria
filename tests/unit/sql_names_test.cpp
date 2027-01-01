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

// Programs that name SQL's relations without a word (docs/query-core-design.md, 2). The laws:
//  - such a program gives the rows of the one with a `.table` and a `.decl` for each name, and of the query in SQL;
//  - Q4: tables made, renamed and dropped after the definition do what they do to a view in SQL;
//  - an error has its place in the text as it was written.

#include "../../dsl-engine/sql/lib/analyze/analyze.hpp"

#include <memoria/sql/database.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;

namespace {

void exec(Database& db, const std::string& text)
{
    auto r = db.exec(text);
    if (!r) FAIL(text + ": " + to_string(r.error()));
}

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

// The columns' names and types of a query.
std::string shape(Database& db, const std::string& text)
{
    exec(db, "DROP VIEW IF EXISTS shape_of");
    exec(db, "CREATE TEMP VIEW shape_of AS " + text);
    return rows(db, "SELECT string_agg(attname || ' ' || format_type(atttypid, -1), ', ' ORDER BY attnum) FROM pg_attribute WHERE attrelid = 'shape_of'::regclass AND attnum > 0");
}

struct Refused {
    std::string state, message, hint;
    std::string at;     // the text from the error's place on
    bool operator==(const Refused&) const = default;
};

Refused refused(Database& db, const std::string& text)
{
    auto r = db.exec(text);
    if (r) FAIL("taken: " + text);
    const int pos = sql_position(r.error());
    return {std::string(sqlstate(r.error())), sql_message(r.error()), sql_hint(r.error()), pos ? text.substr(size_t(pos - 1), 12) : std::string()};
}

struct TempFile {
    std::string path = (std::filesystem::temp_directory_path() / std::format("memoria_names_{}.db", ::getpid())).string();
    TempFile() { std::filesystem::remove(path); }
    ~TempFile() { std::filesystem::remove(path); }
};

// Orders with and without a customer, a city that is not known, two equal rows of a table without a key.
void shop(Database& db)
{
    exec(db, "CREATE TABLE customers(id int PRIMARY KEY, name text NOT NULL, city text)");
    exec(db, "CREATE TABLE orders(id int PRIMARY KEY, customer int, due date NOT NULL, amount numeric, note jsonb)");
    exec(db, "CREATE TABLE visits(customer int NOT NULL, page text NOT NULL)");
    exec(db, "INSERT INTO customers VALUES (1, 'Ann', 'Oslo'), (2, 'Bob', NULL), (3, 'Eve', 'Rome')");
    exec(db, "INSERT INTO orders VALUES (10, 1, '2026-01-01', 5, '{}'), (11, 1, '2026-06-01', 7.50, NULL), (12, 2, '2026-01-02', NULL, NULL), (13, NULL, '2026-01-03', 1, NULL)");
    exec(db, "INSERT INTO visits VALUES (1, 'a'), (1, 'a'), (1, 'b'), (3, 'a')");
}

std::string asked(Database& db, const std::string& program, const std::string& rest = "ORDER BY 1") { return rows(db, "SELECT * FROM (DATALOG $$" + program + "$$) x " + rest); }

}

TEST_CASE("names: a program reads tables by their names and their columns' names", "[sql][names]")
{
    auto db = Database::open();
    REQUIRE(db);
    shop(*db);
    SECTION("a join as a view")
    {
        exec(*db, "CREATE VIEW late AS DATALOG $$\n    late(o, city) :- orders(id: o, customer: c, due: d), customers(id: c, city: city), d < \"2026-02-01\".\n$$");
        CHECK(rows(*db, "SELECT * FROM late") == "10,Oslo");
        CHECK(shape(*db, "SELECT * FROM late") == "o bigint, city text");
        CHECK(rows(*db, "SELECT o FROM late WHERE city = 'Oslo'") == "10");
        // What is kept lacks nothing, and makes the same view.
        const std::string def = rows(*db, "SELECT pg_get_viewdef('late'::regclass)");
        INFO(def);
        CHECK(def.contains(".table orders(id, customer not null, due)"));
        CHECK(def.contains(".table customers(id, city not null)"));
        CHECK(def.contains(".decl late(o: number, city: symbol)"));
        CHECK(def.contains(".output late"));
        exec(*db, "CREATE VIEW again AS " + def);
        CHECK(rows(*db, "SELECT * FROM again") == "10,Oslo");
        CHECK(rows(*db, "SELECT pg_get_viewdef('again'::regclass)") == def);
    }
    SECTION("materialized, and kept by the circuit")
    {
        const std::string program = "DATALOG $$ spent(c, s) :- customers(id: c), s = count : { orders(customer: c) }. $$";
        exec(*db, "CREATE MATERIALIZED VIEW m AS " + program);
        exec(*db, "CREATE MATERIALIZED VIEW k WITH (incremental = true) AS " + program);
        CHECK(rows(*db, "SELECT * FROM m ORDER BY 1") == "1,2 2,1 3,0");
        CHECK(rows(*db, "SELECT * FROM k ORDER BY 1") == "1,2 2,1 3,0");
        exec(*db, "UPDATE orders SET customer = 3 WHERE id IN (11, 13)");
        CHECK(rows(*db, "SELECT * FROM k ORDER BY 1") == "1,1 2,1 3,2");
        exec(*db, "REFRESH MATERIALIZED VIEW m");
        CHECK(rows(*db, "SELECT * FROM m ORDER BY 1") == "1,1 2,1 3,2");
    }
    SECTION("by place all columns, by name any, in any order")
    {
        CHECK(asked(*db, "r(n, i) :- customers(i, n, _).") == "Ann,1 Bob,2 Eve,3");
        CHECK(asked(*db, "r(n, i) :- customers(name: n, id: i).") == "Ann,1 Bob,2 Eve,3");
        CHECK(asked(*db, "r(n) :- customers(id: 2, name: n).") == "Bob");
        CHECK(asked(*db, "r(i) :- customers(city: \"Rome\", id: i).") == "3");
        CHECK(asked(*db, "r(n) :- customers( /* (, */ (2) , // a comment, with a comma\n n, _ ).") == "Bob");
        CHECK(asked(*db, "r(n) :- customers(_, n, _).") == "Ann Bob Eve");
        CHECK(asked(*db, "r(n) :- Customers(NAME: n, \"id\": 1).") == "Ann");
    }
    SECTION("a component reads tables, in each of its instances")
    {
        CHECK(asked(*db, ".comp C { .decl p(i: number) p(i) :- orders(i, c, _, _, _), who(c). .decl who(c: number) } .init a = C .init b = C "
                         "a.who(1). b.who(2). r(\"a\", i) :- a.p(i). r(\"b\", i) :- b.p(i).", "ORDER BY 1, 2") == "a,10 a,11 b,12");
    }
    SECTION("columns whose names need quotes")
    {
        exec(*db, "CREATE TABLE odd(\"Full Name\" text NOT NULL, count int, \"not\" int NOT NULL)");
        exec(*db, "INSERT INTO odd VALUES ('x', 1, 2), ('y', NULL, 3)");
        CHECK(asked(*db, "r(n, c, o) :- odd(n, c, o).") == "x,1,2");
        CHECK(asked(*db, "r(n, o) :- odd(\"Full Name\": n, \"count\": null, \"not\": o).") == "y,3");
        CHECK(asked(*db, "r(1) :- odd(\"count\": null).") == "1");
    }
    SECTION("what rules derive is read by names too")
    {
        CHECK(asked(*db, "has(c, i) :- orders(id: i, customer: c). r(i) :- has(i: i, c: 1).") == "10 11");
        CHECK(asked(*db, ".decl has(who: number, what: number) has(c, i) :- orders(id: i, customer: c). r(i) :- has(what: i, who: 1).") == "10 11");
        // A head that names its columns names them for all.
        CHECK(shape(*db, "SELECT * FROM (DATALOG $$ r(city: c, n: n) :- customers(name: n, city: c). r(n: \"x\", city: \"y\"). $$) x") == "city text, n text");
        CHECK(asked(*db, "r(city: c, n: n) :- customers(name: n, city: c). r(n: \"x\", city: \"y\").") == "Oslo,Ann Rome,Eve y,x");
        CHECK(shape(*db, "SELECT * FROM (DATALOG $$ r(a, b) :- customers(name: a, city: b). r(who: \"x\", city: \"y\"). $$) x") == "who text, city text");
        // Or the one with the most variables does.
        CHECK(shape(*db, "SELECT * FROM (DATALOG $$ r(\"x\", 1). r(n, i) :- customers(name: n, id: i). r(z, 2) :- customers(name: z). $$) x") == "n text, i bigint");
    }
    SECTION("recursion, negation, aggregates")
    {
        exec(*db, "CREATE TABLE roads(a int NOT NULL, b int NOT NULL)");
        exec(*db, "INSERT INTO roads VALUES (1, 2), (2, 3), (3, 4)");
        CHECK(asked(*db, "reach(x, y) :- roads(x, y). reach(x, z) :- reach(x, y), roads(y, z). .output reach", "ORDER BY 1, 2") == "1,2 1,3 1,4 2,3 2,4 3,4");
        CHECK(asked(*db, "reach(x, y) :- roads(x, y). reach(x, z) :- reach(x, y), roads(y, z).", "WHERE x = 2 ORDER BY 2") == "2,3 2,4");
        CHECK(asked(*db, "none(n) :- customers(id: i, name: n), !orders(customer: i).") == "Eve");
        CHECK(asked(*db, "r(x) :- x = max i : orders(id: i).") == "13");
    }
}

TEST_CASE("names: a variable stands for a value, null for none", "[sql][names]")
{
    auto db = Database::open();
    REQUIRE(db);
    shop(*db);
    CHECK(asked(*db, "r(i) :- orders(id: i).") == "10 11 12 13");
    CHECK(asked(*db, "r(i, c) :- orders(id: i, customer: c).") == "10,1 11,1 12,2");
    CHECK(asked(*db, "r(i) :- orders(id: i, customer: null).") == "13");
    CHECK(asked(*db, "r(i) :- orders(id: i, customer: _).") == "10 11 12 13");
    CHECK(asked(*db, "r(i) :- orders(id: i, customer: null, amount: null).") == "");
    // In one program all of them: each atom has its rows.
    CHECK(asked(*db, "r(i, \"some\") :- orders(id: i, customer: c), c > 0. r(i, \"none\") :- orders(id: i, customer: null). r(i, \"any\") :- orders(id: i).", "ORDER BY 1, 2")
          == "10,any 10,some 11,any 11,some 12,any 12,some 13,any 13,none");
    CHECK(asked(*db, "r(n) :- customers(name: n, city: null).") == "Bob");
    CHECK(asked(*db, "r(n) :- customers(_, n, null).") == "Bob");
    CHECK(asked(*db, "r(n) :- customers(id: i, name: n), !customers(id: i, city: null).") == "Ann Eve");
    // By a .table it is a column that says true.
    CHECK(shape(*db, "SELECT * FROM (DATALOG $$ .table orders(id, customer as none null) r(i, n) :- orders(i, n). $$) x") == "i bigint, n boolean");
    CHECK(asked(*db, ".table orders(id, customer as none null) r(i, n) :- orders(i, n).") == "13,t");
    // Only whether there is such a row, or any.
    CHECK(asked(*db, "r(1) :- customers(city: null).") == "1");
    CHECK(asked(*db, "r(1) :- customers(name: _).") == "1");
    // Kept by the circuit, over a table and over views of both languages.
    exec(*db, "CREATE MATERIALIZED VIEW low WITH (incremental = true) AS SELECT id, customer, note FROM orders WHERE id < 13");
    exec(*db, "CREATE MATERIALIZED VIEW sure WITH (incremental = true) AS DATALOG $$ sure(i, c) :- orders(id: i, customer: c). $$");
    exec(*db, "CREATE MATERIALIZED VIEW over WITH (incremental = true) AS DATALOG $$ none(i) :- low(id: i, customer: null), low(id: i, note: null). some(i) :- low(id: i, customer: _), i > 0. "
              "r(1, n) :- n = count : { none(_) }. r(2, n) :- n = count : { some(_) }. r(3, n) :- n = count : { sure(i: i, c: null) }. r(4, n) :- n = count : { orders(id: i, note: null) }. $$");
    CHECK(rows(*db, "SELECT * FROM over ORDER BY 1") == "1,0 2,3 3,0 4,3");
    exec(*db, "CREATE MATERIALIZED VIEW k WITH (incremental = true) AS DATALOG $$ r(i) :- orders(id: i, customer: null). $$");
    CHECK(rows(*db, "SELECT * FROM k ORDER BY 1") == "13");
    exec(*db, "UPDATE orders SET customer = NULL WHERE id = 10");
    exec(*db, "UPDATE orders SET customer = 2 WHERE id = 13");
    CHECK(rows(*db, "SELECT * FROM k ORDER BY 1") == "10");
    CHECK(rows(*db, "SELECT * FROM over ORDER BY 1") == "1,0 2,3 3,0 4,3");
    // Two views of one column: who has it, and who has not. One that is never NULL is never none.
    exec(*db, "CREATE MATERIALIZED VIEW named WITH (incremental = true) AS DATALOG $$ r(i, n) :- customers(id: i, name: n). $$");
    exec(*db, "CREATE MATERIALIZED VIEW unnamed WITH (incremental = true) AS DATALOG $$ r(i) :- customers(id: i, name: null). $$");
    exec(*db, "CREATE MATERIALIZED VIEW says WITH (incremental = true) AS DATALOG $$ .table low(id not null, note as none null) .table customers(id as i, city as none null) "
              ".decl r(i: number, n: boolean) r(i, n) :- low(i, n). r(-i, n) :- customers(i, n). $$");
    CHECK(rows(*db, "SELECT * FROM named ORDER BY 1") == "1,Ann 2,Bob 3,Eve");
    CHECK(rows(*db, "SELECT * FROM unnamed") == "");
    CHECK(rows(*db, "SELECT * FROM says ORDER BY 1") == "-2,t 11,t 12,t");
    exec(*db, "UPDATE orders SET note = NULL");
    CHECK(rows(*db, "SELECT * FROM over ORDER BY 1") == "1,1 2,3 3,0 4,4");
}

TEST_CASE("names: rows are counted as rows", "[sql][names]")
{
    auto db = Database::open();
    REQUIRE(db);
    shop(*db);
    // By its key, whatever columns are named, and whatever other atoms name.
    CHECK(asked(*db, "r(n) :- n = count : orders(customer: 1).") == "2");
    CHECK(asked(*db, "r(n) :- n = count : orders(due: _).") == "4");
    exec(*db, "INSERT INTO orders VALUES (14, 1, '2026-06-01', 7.50, NULL), (15, 3, '2026-06-01', 2, NULL)");
    exec(*db, "CREATE TABLE points(id int PRIMARY KEY, who int NOT NULL, n int NOT NULL)");
    exec(*db, "INSERT INTO points VALUES (1, 1, 5), (2, 1, 5), (3, 2, 1)");
    CHECK(asked(*db, "r(w, s) :- points(who: w), s = sum n : points(who: w, n: n).") == "1,10 2,1");
    // A table without a key: its rows are those that differ.
    CHECK(asked(*db, "r(n) :- n = count : visits(customer: 1).") == "2");
    exec(*db, "CREATE VIEW cities AS SELECT id, city FROM customers");
    CHECK(asked(*db, "r(n) :- n = count : cities(city: \"Oslo\").") == rows(*db, "SELECT count(DISTINCT id) FROM cities WHERE city = 'Oslo'"));
    CHECK(asked(*db, "r(1) :- cities(id: _).") == "1");
    exec(*db, "CREATE TABLE long(d interval PRIMARY KEY, n int NOT NULL)");
    const auto l = refused(*db, "SELECT * FROM (DATALOG $$ r(n) :- n = count : long(n: 1). $$) x");
    CHECK(l.message == "column \"d\" of \"long\" is interval, which a Datalog program cannot read yet");
    CHECK(l.at == "long(n: 1). ");
    // The rows of a program are never NULL.
    exec(*db, "CREATE VIEW living AS DATALOG $$ living(i, t) :- customers(id: i, city: t). $$");
    CHECK(asked(*db, "r(n) :- n = count : living(t: _).") == "2");
    CHECK(asked(*db, "c(i, t) :- cities(id: i, city: t). r(n) :- n = count : c(t: \"Oslo\").") == "1");
}

// Rows with NULLs and without a key: those that differ, as a query of SQL counts them; in the planner's query, in the engine of
// programs, in the circuit of views and in the one of a module's rules.
TEST_CASE("names: rows without a key are told apart by their NULLs too", "[sql][names]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE z(i int, x text, f boolean, d date, m numeric, u uuid, r real, h time, s timestamptz)");
    exec(*db, "CREATE VIEW over_z AS SELECT i, x, m FROM z");
    const std::vector<std::string> programs{
        "r(n) :- n = count : z(i: _).", "r(n) :- n = count : z(i: 1).", "r(x, n) :- z(x: x), n = count : z(x: x).", "r(x, n) :- z(x: x), n = sum i : z(x: x, i: i).",
        "r(n) :- n = count : z(i: null).", "r(n) :- n = count : over_z(m: _).", "r(x, n) :- over_z(x: x), n = count : over_z(x: x).", "r(1) :- z(i: _). r(2) :- over_z(x: _)."};
    const std::vector<std::string> queries{
        "SELECT count(*) FROM (SELECT DISTINCT * FROM z) q", "SELECT count(*) FROM (SELECT DISTINCT * FROM z WHERE i = 1) q",
        "SELECT x, count(*) FROM (SELECT DISTINCT * FROM z) q WHERE x IS NOT NULL GROUP BY x ORDER BY 1",
        "SELECT x, sum(coalesce(i, 0)) FROM (SELECT DISTINCT * FROM z) q WHERE x IS NOT NULL GROUP BY x ORDER BY 1",
        "SELECT count(*) FROM (SELECT DISTINCT * FROM z WHERE i IS NULL) q", "SELECT count(*) FROM (SELECT DISTINCT * FROM over_z) q",
        "SELECT x, count(*) FROM (SELECT DISTINCT * FROM over_z) q WHERE x IS NOT NULL GROUP BY x ORDER BY 1",
        "SELECT 1 WHERE EXISTS (SELECT 1 FROM z) UNION ALL SELECT 2 WHERE EXISTS (SELECT 1 FROM z) ORDER BY 1"};
    for (size_t i = 0; i < programs.size(); i++) {
        exec(*db, std::format("CREATE MATERIALIZED VIEW v{} WITH (incremental = true) AS DATALOG $$ {} $$", i, programs[i]));
        // The second in a machine: for its key.
        for (const char* more: {"", ".decl one(a: int, b: int) key a one(x, 1) :- x = 1. "}) {
            exec(*db, std::format("create module as $m$module {}{};\npub rules w() {{ {}{} }}$m$", *more ? "k" : "p", i, more, programs[i]));
        }
    }
    int counted = 0;
    const auto check = [&] {
        for (size_t i = 0; i < programs.size(); i++) {
            INFO(programs[i]);
            const std::string is = rows(*db, queries[i]);
            CHECK(asked(*db, programs[i]) == is);
            CHECK(rows(*db, std::format("SELECT * FROM v{} ORDER BY 1", i)) == is);
            Binder::programs_by_engine = true;
            CHECK(asked(*db, programs[i], "ORDER BY 1 -- by the engine") == is);
            Binder::programs_by_engine = false;
            const auto given = [&](const char* m) { return rows(*db, std::format("select r -> 'value' from reeve_try($r$return rows(sql select * from ${{{}{}.w().r}} s order by 1);$r$) r", m, i)); };
            CHECK(given("k") == given("p"));
            CHECK(given("k").starts_with("["));
            counted += given("k").contains("2");
        }
    };
    check();
    // A value that is the constant of those without one is another row.
    exec(*db, "INSERT INTO z VALUES (NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL), (NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL)");
    exec(*db, "INSERT INTO z(i, x) VALUES (0, NULL), (1, 'a'), (1, 'a'), (1, ''), (1, NULL), (NULL, 'a'), (0, 'a')");
    check();
    exec(*db, "INSERT INTO z(i, x, f) VALUES (1, 'a', false), (1, 'a', true)");
    exec(*db, "INSERT INTO z(i, x, d) VALUES (1, 'a', 'epoch'), (1, 'b', NULL)");
    exec(*db, "INSERT INTO z(i, x, m) VALUES (1, 'a', 0), (1, 'a', 0.0), (1, 'a', 1.50), (1, 'b', 1.5)");
    exec(*db, "INSERT INTO z(i, x, u) VALUES (1, 'a', '00000000-0000-0000-0000-000000000000')");
    exec(*db, "INSERT INTO z(i, x, r) VALUES (1, 'a', 0), (1, 'a', 2.5)");
    exec(*db, "INSERT INTO z(i, x, h) VALUES (1, 'a', '00:00'), (1, 'a', '12:00')");
    exec(*db, "INSERT INTO z(i, x, s) VALUES (1, 'a', 'epoch')");
    check();
    exec(*db, "UPDATE z SET i = NULL WHERE x = 'b'");
    exec(*db, "DELETE FROM z WHERE x IS NULL");
    check();
    CHECK(counted > 5);
    // A program may ask so itself. A column that is never NULL says false.
    exec(*db, "CREATE TABLE k(id int PRIMARY KEY, v int)");
    exec(*db, "INSERT INTO k VALUES (1, 5), (2, NULL), (3, 0)");
    const std::string says = ".table k(id, v or 0, v as none is null, id as never is null) .decl r(i: number, v: number, n: boolean, e: boolean) r(i, v, n, e) :- k(i, v, n, e).";
    CHECK(asked(*db, says) == "1,5,f,f 2,0,t,f 3,0,f,f");
    exec(*db, "CREATE MATERIALIZED VIEW told WITH (incremental = true) AS DATALOG $$ " + says + " $$");
    exec(*db, "UPDATE k SET v = NULL WHERE id = 1");
    CHECK(rows(*db, "SELECT * FROM told ORDER BY 1") == "1,0,t,f 2,0,t,f 3,0,f,f");
    exec(*db, "CREATE MATERIALIZED VIEW over_told WITH (incremental = true) AS DATALOG $$ .table told(i, n as x is null) .decl r(i: number, x: boolean) r(i, x) :- told(i, x). $$");
    CHECK(rows(*db, "SELECT * FROM over_told ORDER BY 1") == "1,f 2,f 3,f");
    // The same column as its value and as what it says, each in the circuit by itself.
    exec(*db, "CREATE MATERIALIZED VIEW as_value WITH (incremental = true) AS DATALOG $$ .table k(id) .decl r(i: number) r(i) :- k(i). $$");
    exec(*db, "CREATE MATERIALIZED VIEW as_asked WITH (incremental = true) AS DATALOG $$ .table k(id as x is null) .decl r(x: boolean) r(x) :- k(x). $$");
    CHECK(rows(*db, "SELECT * FROM as_value ORDER BY 1") == "1 2 3");
    CHECK(rows(*db, "SELECT * FROM as_asked") == "f");
    // A table that has the name which the program would give to the answer.
    exec(*db, "CREATE TABLE named(a int, null_1 int, null_2 int)");
    exec(*db, "INSERT INTO named VALUES (1, NULL, NULL), (NULL, 1, NULL), (NULL, NULL, 1), (1, NULL, NULL)");
    CHECK(asked(*db, "r(n) :- n = count : named(a: _).") == "3");
    CHECK(asked(*db, "r(x) :- named(a: _), x = 1.") == "1");
    exec(*db, "CREATE VIEW of_named AS DATALOG $$ r(n) :- n = count : named(a: _). $$");
    const std::string text = rows(*db, "SELECT pg_get_viewdef('of_named'::regclass)");
    INFO(text);
    for (const char* name: {"a as null_1_ is null", "null_1 as null_2_ is null", "null_2 as null_3 is null"}) CHECK(text.contains(name));
}

TEST_CASE("names: types are SQL's, and follow from the rules", "[sql][names]")
{
    auto db = Database::open();
    REQUIRE(db);
    shop(*db);
    CHECK(shape(*db, "SELECT * FROM (DATALOG $$ r(d, a, d2, 1.5) :- orders(due: d, amount: a), d2 = d + 1. $$) x") == "d date, a numeric, d2 date, c4 double precision");
    CHECK(asked(*db, "r(i, d2) :- orders(id: i, due: d), d2 = d + 1, i < 11.") == "10,2026-01-02");
    // In whatever order the body says it, and through aggregates.
    CHECK(shape(*db, "SELECT * FROM (DATALOG $$ r(w, d) :- w = z, z = y, y = x, x = d, orders(due: d). $$) x") == "w date, d date");
    CHECK(shape(*db, "SELECT * FROM (DATALOG $$ r(i, w) :- w = z, z = y, y = max d : { orders(customer: i, due: d) }, customers(id: i). $$) x") == "i bigint, w date");
    CHECK(asked(*db, "r(i) :- orders(id: i, amount: \"7.5\").") == "11");
    // A program may say some of it by .table and .decl.
    CHECK(asked(*db, ".table orders as o(id, due as d) r(i) :- o(i, d), customers(id: i2), i2 = i - 9, d < \"2026-02-01\".") == "10 12");
    CHECK(asked(*db, ".decl r(i: number) r(i) :- customers(id: i).") == "1 2 3");
}

TEST_CASE("names: the output", "[sql][names]")
{
    auto db = Database::open();
    REQUIRE(db);
    shop(*db);
    // One that no other rule reads, or the one of the view's name.
    exec(*db, "CREATE VIEW a AS DATALOG $$ a(i) :- customers(id: i). b(i) :- a(i), i > 1. c(i) :- a(i). $$");
    CHECK(rows(*db, "SELECT * FROM a ORDER BY 1") == "1 2 3");
    CHECK(asked(*db, "a(i) :- customers(id: i). b(i) :- a(i), i > 1.") == "2 3");
    auto r = refused(*db, "CREATE VIEW v AS DATALOG $$ a(i) :- customers(id: i). b(i) :- customers(id: i). $$");
    CHECK(r.state == "42P16");
    CHECK(r.message == "the program of a view has no output");
    CHECK(r.hint == "Name the relation that is the view's rows: .output r. No other rule reads 'a', 'b'.");
    exec(*db, "CREATE VIEW v AS DATALOG $$ .output b a(i) :- customers(id: i). b(i) :- customers(id: i). $$");
    CHECK(rows(*db, "SELECT count(*) FROM v") == "3");
}

TEST_CASE("names: Q4, as in SQL after the definition", "[sql][names]")
{
    TempFile f;
    {
        auto db = Database::open(f.path);
        REQUIRE(db);
        shop(*db);
        exec(*db, "CREATE SCHEMA crm");
        exec(*db, "CREATE TABLE crm.orders(id int PRIMARY KEY, customer int NOT NULL)");
        exec(*db, "INSERT INTO crm.orders VALUES (100, 1)");
        exec(*db, "CREATE VIEW v AS DATALOG $$ r(i, n) :- orders(id: i, customer: c), customers(id: c, name: n). $$");
        exec(*db, "CREATE VIEW two AS DATALOG $$ r(i) :- crm.orders(id: i). r(i) :- orders(id: i). $$");
        const std::string was = "10,Ann 11,Ann 12,Bob";
        CHECK(rows(*db, "SELECT * FROM v ORDER BY 1") == was);
        CHECK(rows(*db, "SELECT * FROM two ORDER BY 1") == "10 11 12 13 100");
        // Another search path, and a table of the name in a schema before it.
        exec(*db, "SET search_path = crm, public");
        CHECK(rows(*db, "SELECT * FROM v ORDER BY 1") == was);
        CHECK(asked(*db, "r(i) :- orders(id: i).") == "100");
        exec(*db, "RESET search_path");
        // Renames.
        exec(*db, "ALTER TABLE orders RENAME TO sales");
        exec(*db, "ALTER TABLE sales RENAME COLUMN customer TO count");
        exec(*db, "ALTER TABLE customers RENAME COLUMN name TO \"Full Name\"");
        CHECK(rows(*db, "SELECT * FROM v ORDER BY 1") == was);
        const std::string def = rows(*db, "SELECT pg_get_viewdef('v'::regclass)");
        INFO(def);
        exec(*db, "CREATE VIEW w AS " + def);
        CHECK(rows(*db, "SELECT * FROM w ORDER BY 1") == was);
        // Another table of the old name.
        exec(*db, "CREATE TABLE orders(id int, customer int)");
        CHECK(rows(*db, "SELECT * FROM v ORDER BY 1") == was);
        CHECK(refused(*db, "DROP TABLE sales").state == "2BP01");
        CHECK(refused(*db, "ALTER TABLE customers DROP COLUMN \"Full Name\"").state == "2BP01");
        exec(*db, "ALTER TABLE customers DROP COLUMN city");
        exec(*db, "ALTER TABLE customers ADD COLUMN age int");
        CHECK(rows(*db, "SELECT * FROM v ORDER BY 1") == was);
    }
    auto db = Database::open(f.path);
    REQUIRE(db);
    CHECK(rows(*db, "SELECT * FROM v ORDER BY 1") == "10,Ann 11,Ann 12,Bob");
    exec(*db, "DROP TABLE sales CASCADE");
    CHECK(rows(*db, "SELECT * FROM v").starts_with("42P01"));
}

TEST_CASE("names: where a program finds them", "[sql][names]")
{
    auto db = Database::open();
    REQUIRE(db);
    shop(*db);
    // What the program derives comes first.
    CHECK(asked(*db, "orders(1). r(i) :- orders(i).") == "1");
    // Views, partitions, temporary tables, a WITH, the catalog's relations.
    exec(*db, "CREATE VIEW oslo AS SELECT id, name FROM customers WHERE city = 'Oslo'");
    CHECK(asked(*db, "r(n) :- oslo(name: n).") == "Ann");
    exec(*db, "CREATE TABLE parts(a int NOT NULL, b int) PARTITION BY RANGE (a)");
    exec(*db, "CREATE TABLE parts_1 PARTITION OF parts FOR VALUES FROM (0) TO (10)");
    exec(*db, "INSERT INTO parts VALUES (1, 2), (2, NULL)");
    CHECK(asked(*db, "r(a) :- parts(a: a, b: _).") == "1 2");
    CHECK(rows(*db, "WITH mine AS (SELECT 7 AS x) SELECT * FROM (DATALOG $$ r(x) :- mine(x: x). $$) t") == "7");
    CHECK(rows(*db, "WITH orders AS (SELECT 7 AS id) SELECT * FROM (DATALOG $$ r(x) :- orders(id: x). $$) t") == "7");
    exec(*db, "CREATE TABLE wide(a int, b int, c int, d int, e int, f int, g int, h int, i int, j int, k int, l int, m int)");
    CHECK(asked(*db, "r(n) :- pg_class(relnatts: n, relkind: _), n = 13.") == "13");
    CHECK(asked(*db, "r(n) :- pg_catalog.pg_class(relnatts: n), n = 13.") == "13");
    CHECK(asked(*db, "r(n) :- pg_class(relname: n).").starts_with("0A000: column \"relname\" of \"pg_class\" is name"));
    exec(*db, "CREATE TABLE \"order\"(\"select\" int NOT NULL, \"from\" int)");
    exec(*db, "INSERT INTO \"order\" VALUES (1, 2)");
    CHECK(asked(*db, "r(a, b) :- order(select: a, from: b).") == "1,2");
    exec(*db, "CREATE TEMP TABLE scratch(a int NOT NULL)");
    exec(*db, "INSERT INTO scratch VALUES (5)");
    exec(*db, "CREATE VIEW over_temp AS DATALOG $$ r(a) :- scratch(a: a). $$");
    CHECK(rows(*db, "SELECT relpersistence FROM pg_class WHERE relname = 'over_temp'") == "t");
    CHECK(refused(*db, "CREATE MATERIALIZED VIEW mt AS DATALOG $$ r(a) :- scratch(a: a). $$").state == "0A000");
    // Parameters, a function's body, a prepared statement.
    exec(*db, "CREATE FUNCTION orders_of(n text) RETURNS bigint LANGUAGE sql AS 'SELECT count(*) FROM (DATALOG $p$ r(i, n) :- orders(id: i, customer: c), customers(id: c, name: n). $p$) x WHERE x.n = $1'");
    CHECK(rows(*db, "SELECT orders_of('Ann'), orders_of('Eve')") == "2,0");
    // A statement that is prepared sees the table as it is when it runs.
    exec(*db, "PREPARE p AS SELECT * FROM (DATALOG $$ r(x) :- visits(customer: x). $$) t ORDER BY 1");
    CHECK(rows(*db, "EXECUTE p") == "1 3");
    exec(*db, "ALTER TABLE visits RENAME COLUMN page TO site");
    CHECK(rows(*db, "EXECUTE p") == "1 3");
    exec(*db, "ALTER TABLE visits RENAME COLUMN customer TO who");
    CHECK(rows(*db, "EXECUTE p").starts_with("42703"));
}

TEST_CASE("names: rights", "[sql][names]")
{
    auto db = Database::open();
    REQUIRE(db);
    shop(*db);
    exec(*db, "CREATE ROLE clerk");
    exec(*db, "GRANT SELECT (id, name) ON customers TO clerk");
    exec(*db, "SET ROLE clerk");
    // The columns that are read, and no more.
    CHECK(asked(*db, "r(n) :- customers(id: 1, name: n).") == "Ann");
    CHECK(asked(*db, "r(n) :- customers(1, n, _).") == "Ann");
    CHECK(asked(*db, "r(n) :- customers(id: 1, city: n).").starts_with("42501"));
    CHECK(asked(*db, "r(i) :- orders(id: i).").starts_with("42501"));
    exec(*db, "RESET ROLE");
    exec(*db, "CREATE VIEW all_of AS SELECT * FROM customers");
    exec(*db, "GRANT SELECT (id) ON all_of TO clerk");
    exec(*db, "SET ROLE clerk");
    CHECK(asked(*db, "r(i) :- all_of(id: i).") == rows(*db, "SELECT id FROM all_of ORDER BY 1"));
    CHECK(asked(*db, "r(i) :- all_of(name: i).").starts_with("42501"));
}

TEST_CASE("names: errors have their places in the text as it is written", "[sql][names]")
{
    auto db = Database::open();
    REQUIRE(db);
    shop(*db);
    const auto at = [&](const std::string& program) { return refused(*db, "SELECT * FROM (DATALOG $$" + program + "$$) x"); };
    CHECK(at("r(i) :- customers(id: i), ordrs(id: i).")
          == Refused{"42P01", "relation 'ordrs' is not declared", "It stands at no rule's beginning, and SQL has no table or view of that name on the search path.", "ordrs(id: i)"});
    CHECK(at("sold(1). r(i) :- solt(i).").message == "relation 'solt' is not declared; did you mean 'sold'?");
    CHECK(at("orders(1). r(i) :- order(i).").message == "relation 'order' is not declared; did you mean 'orders'?");
    CHECK(at("r(i) :- no.orders(id: i).").hint == "It stands at no rule's beginning, and SQL has no table or view of that name.");
    CHECK(at("r(i) :- customers(id: i, town: t), i > 0.")
          == Refused{"42703", "relation 'customers' has no column 'town'", "Its columns are id, name, city.", "town: t), i "});
    CHECK(at("r(i) :- customers(id: i, id: 2).").message == "column 'id' of 'customers' is given twice");
    CHECK(at("r(i) :- customers(id: i, id: _).").message == "column 'id' of 'customers' is given twice");
    CHECK(at("r(i) :- customers(id: i, id: _).").at == "id: _).$$) x");
    CHECK(at("a.r(i) :- customers(id: i).").message == "relation 'a.r' is not declared");
    CHECK(at("a.r(i) :- customers(id: i).").at == "a.r(i) :- cu");
    // What the circuit does not take is found in the whole text.
    CHECK(refused(*db, "CREATE MATERIALIZED VIEW mv WITH (incremental = true) AS DATALOG $$ r(ord(n)) :- customers(_, n, _). $$").at == "ord(n)) :- c");
    CHECK(refused(*db, "CREATE MATERIALIZED VIEW mv WITH (incremental = true) AS DATALOG $$ mv(x) :- customers(_, n, _), customers(name: n), x = ord(n). s(1). $$").at == "ord(n). s(1)");
    // No variable is called null.
    CHECK(at("h(i, c) :- orders(id: i, customer: c). r(i) :- h(i, null).")
          == Refused{"42601", "null stands for a column of a table only: orders(customer: null)", "A relation of the program has no NULLs, and no value is equal to one. _ is for any value.", "null).$$) x"});
    CHECK(at("r(i) :- orders(id: i, customer: c), c = null.").at == "null.$$) x");
    CHECK(at("r(i, null) :- orders(id: i).").at == "null) :- ord");
    CHECK(at(".decl r(i: number) .output r .decl s(i: number) s(1). r(null) :- s(null).").at == "null) :- s(n");
    CHECK(asked(*db, "r(i, \"$program$\") :- customers(id: i), i = 1.") == "1,$program$");
    CHECK(at("r(i) :- customers(i, n).")
          == Refused{"42601", "'customers' has 3 columns, 2 given", "Name those that are wanted, customers(id: x): its columns are id, name, city.", "customers(i,"});
    CHECK(at("r(i) :- customers(id: i, \"x\").").message == "the arguments of 'customers' are by their columns' names or by their places, not both");
    CHECK(at("r(i) :- orders(id: i, note: n).").state == "0A000");
    CHECK(at("r(i) :- orders(id: i, note: n).").at == "note: n).$$)");
    // Those of the analysis, after an atom that was changed.
    CHECK(at("r(i) :- customers(i, _, _), orders(i, _, _, _, _), i > j.").at == "> j.$$) x");
    CHECK(at("r(i, z) :- customers(i, _, _).").message == "variable z in the head is not grounded");
    CHECK(at("r(i, count : { orders(id: i) }) :- customers(i, _, _).").message == "an aggregate in the head; bind it in the body: x = count : { ... }");
    CHECK(at("r(i) :- customers(i, _, _), orders(id: i, due: d), d > 5.") == Refused{"42804", "5 is a number, not a date", "Write it as \"2026-12-31\".", "5.$$) x"});
    CHECK(at("has(c, i) :- orders(id: i, customer: c). r(i) :- has(who: i).").at == "i).$$) x");
    CHECK(at("has(c, i) :- orders(id: i, customer: c). r(i) :- has(who: i).").message == "relation 'has' has no column 'who'");
    CHECK(at("r(x) :- r(x).").state == "42P18");
    // In a quoted text the quotes before it count, and a macro has its source's places.
    auto r = refused(*db, "SELECT * FROM (DATALOG 'r(i) :- customers(id: i, name: \"it''s\"), ordrs(id: i).') x");
    CHECK(r.at == "ordrs(id: i)");
    r = refused(*db, "SELECT * FROM (DATALOG $$\n#define C customers(i, _, _)\nr(i) :- C, orders(town: i).\n$$) x");
    CHECK(r.at == "town: i).\n$$");
    CHECK(rows(*db, "SELECT * FROM (DATALOG $$\n#define C customers(i, _, _)\nr(i) :- C, i > 2.\n$$) x") == "3");
    // What is no relation's column name.
    CHECK(at("r(i) :- customers(id: i), x = fact customers(id: i).").message == "the columns of a fact are by their places: fact customers(..)");
}

TEST_CASE("names: a module's rules read tables", "[sql][names][reeve]")
{
    auto db = Database::open();
    REQUIRE(db);
    shop(*db);
    const auto module = [&](const std::string& text) { return "create or replace module as $m$" + text + "$m$"; };
    const auto value = [&](const std::string& code) { return rows(*db, "select coalesce(r ->> 'value', r ->> 'error') from reeve_try($r$return " + code + ";$r$) r"); };
    // `plain` runs in the batch engine, `keyed` in a machine.
    const std::string text = R"(module m;
pub rules plain(from: relation, least: int) {
    spent(n, k) :- from(who: w), customers(id: w, name: n), k = count : { orders(customer: w, id: i), i >= $least }.
    alone(i) :- orders(id: i, customer: null).
}
pub rules keyed(from: relation, least: int) {
    .decl spent(n: text, k: int) key n
    spent(n, k) :- from(who: w), customers(id: w, name: n), k = count : { orders(customer: w, id: i), i >= $least }.
    alone(i) :- orders(id: i, customer: null).
    named(what: n, k: k) :- spent(k: k, n: n).
}
)";
    exec(*db, module(text));
    for (const std::string set: {"plain", "keyed"}) {
        INFO(set);
        const std::string call = "rows(sql select * from ${m." + set + "(sql { select id as who, 'x' as more from customers }, 11)";
        CHECK(value(call + ".spent} s order by 1)") == R"([{"k": 1, "n": "Ann"}, {"k": 1, "n": "Bob"}, {"k": 0, "n": "Eve"}])");
        CHECK(value(call + ".alone})") == R"([{"i": 13}])");
        exec(*db, "INSERT INTO orders VALUES (14, 3, '2026-01-01', 1, NULL)");
        CHECK(value(call + ".spent} s order by 1)") == R"([{"k": 1, "n": "Ann"}, {"k": 1, "n": "Bob"}, {"k": 1, "n": "Eve"}])");
        exec(*db, "DELETE FROM orders WHERE id = 14");
    }
    CHECK(value("rows(sql select * from ${m.keyed(sql { select id as who from customers }, 11).named} s order by 1)") == R"([{"k": 1, "what": "Ann"}, {"k": 1, "what": "Bob"}, {"k": 0, "what": "Eve"}])");
    // What they read is among what the module uses.
    CHECK(rows(*db, "select string_agg(distinct does || ' ' || relation || '.' || \"column\", ', ') from reeve_uses where module = 'm'") == "read customers.id, read customers.name, read orders.customer, read orders.id");
    CHECK(rows(*db, "select count(problem) from reeve_uses where module = 'm'") == "0");
    CHECK(rows(*db, "select reeve_why('m.plain(sql { select 1 as who }, 11).spent', '{\"n\": \"Ann\"}')").contains("customers(1, \"Ann\")  given"));
    // A column that is not there, by either engine.
    for (const std::string set: {"plain", "keyed"}) {
        INFO(set);
        CHECK(value("rows(m." + set + "(sql { select id as whom from customers }, 11).spent)").contains("relation 'from' has no column 'who'"));
    }
    // The table changes after the definition.
    exec(*db, "ALTER TABLE customers ADD COLUMN age int");
    CHECK(value("rows(m.keyed(sql { select 1 as who }, 11).spent)") == R"([{"k": 1, "n": "Ann"}])");
    exec(*db, "ALTER TABLE customers RENAME COLUMN name TO called");
    for (const std::string set: {"plain", "keyed"}) {
        INFO(set);
        CHECK(value("rows(m." + set + "(sql { select 1 as who }, 11).spent)").contains("relation 'customers' has no column 'name'"));
    }
    CHECK(rows(*db, "select distinct problem from reeve_uses where module = 'm' and problem is not null") == "relation 'customers' has no column 'name'");
    exec(*db, "ALTER TABLE customers RENAME COLUMN called TO name");
    CHECK(value("rows(m.keyed(sql { select 1 as who }, 11).spent)") == R"([{"k": 1, "n": "Ann"}])");
    // Names that are not there are told when the module is made.
    const auto wrong = [&](const std::string& rules) { return refused(*db, module("module n;\nrules r(e: relation) {\n" + rules + "\n}")); };
    auto r = wrong("p(x) :- e(x), ordrs(id: x).");
    CHECK(r.state + " " + r.message == "42601 line 3:15: rules: there is no relation `ordrs`, and the database has no table or view of that name");
    r = wrong("p(x) :- e(x), orders(id: x, town: _).");
    CHECK(r.message + "; " + r.hint == "line 3:15: rules: relation 'orders' has no column 'town'; Its columns are id, customer, due, amount, note.");
    // A column that rules cannot read may be left out, and may be NULL.
    exec(*db, module("module noted;\npub rules r() { p(x) :- orders(x, _, _, _, _), orders(id: x, note: null). }"));
    CHECK(value("len(rows(noted.r().p))") == rows(*db, "SELECT count(*) FROM orders WHERE note IS NULL"));
    r = wrong("p(x) :- orders(id: x, note: n).");
    CHECK(r.message == "line 3:9: rules: column \"note\" of \"orders\" is jsonb, which a Datalog program cannot read yet");
    r = wrong("p(x) :- e(x, null).");
    CHECK(r.message == "line 3:14: rules: null stands for a column of a table only: orders(customer: null)");
    // A dump makes its modules before its tables.
    exec(*db, "SET check_function_bodies = off");
    exec(*db, module("module early;\npub rules r() { p(x) :- later(x: x). }"));
    exec(*db, "RESET check_function_bodies");
    exec(*db, "CREATE TABLE later(x int NOT NULL)");
    exec(*db, "INSERT INTO later VALUES (3)");
    CHECK(value("rows(early.r().p)") == R"([{"x": 3}])");
    // Another search path is another table.
    exec(*db, module("module path;\npub rules r() { .decl k(x: int, n: int) key x k(1, n) :- n = count : { places(name: _) }. named(x) :- places(name: x). }\npub fn all_of() { return rows(sql select * from ${r().named} x order by 1); }")
                  .replace(0, 0, "CREATE TABLE places(name int PRIMARY KEY); CREATE SCHEMA crm; CREATE TABLE crm.places(name text PRIMARY KEY); INSERT INTO places VALUES (7); "
                                 "INSERT INTO crm.places VALUES ('hall'), ('bath');"));
    CHECK(rows(*db, "select path.all_of()") == R"([{"x": 7}])");
    exec(*db, "SET search_path = crm, public");
    CHECK(rows(*db, "select path.all_of()") == R"([{"x": "bath"}, {"x": "hall"}])");
    exec(*db, "RESET search_path");
    r = wrong("p(x) :- q(y: x).\nq(x) :- e(x).");
    CHECK(r.message == "line 3:14: rules: relation 'q' has no column 'y'");
    // A parameter comes before a table of its name.
    exec(*db, module("module o;\npub rules r(orders: relation) { p(x) :- orders(x). }"));
    CHECK(value("rows(o.r(sql select 5 as v).p)") == R"([{"x": 5}])");
}
