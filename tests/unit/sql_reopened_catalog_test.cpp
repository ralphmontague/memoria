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

// A database is opened again after each statement that it took: its catalog's documents
// can be read, and say the same. Each case here is one that left a database that nobody
// could open, or one that had another meaning when it was opened.

#include <memoria/sql/database.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/value.hpp>

#include <memoria/memoria.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <format>
#include <optional>
#include <string>

#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;

namespace {

struct File {
    std::string path = (std::filesystem::temp_directory_path() / std::format("reopened_catalog_{}.mdb", ::getpid())).string();
    File() { std::filesystem::remove(path); }
    ~File() { std::filesystem::remove(path); }
};

struct Reopened {
    File file;
    std::optional<Database> db;

    Reopened() { again(); }
    void again()
    {
        db.reset();
        auto r = Database::open(file.path, StoreKind::oltp);
        if (!r) FAIL("the database can't be opened: " + to_string(r.error()));
        db.emplace(std::move(*r));
    }
    // Each statement, and the database opened after it.
    void run(std::initializer_list<const char*> statements)
    {
        for (const char* s: statements) {
            INFO(s);
            if (auto r = db->exec(s); !r) FAIL(to_string(r.error()));
            again();
        }
    }
    // The statement is refused: its SQLSTATE. The database is as it was.
    std::string refused(const char* s)
    {
        INFO(s);
        auto r = db->exec(s);
        REQUIRE_FALSE(r);
        const std::string state = sqlstate(r.error());
        again();
        return state;
    }
    // A query's rows, their values apart by commas and the rows by semicolons.
    std::string ask(const char* q)
    {
        INFO(q);
        auto s = db->prepare(q);
        if (!s) FAIL(to_string(s.error()));
        std::string out;
        for (;;) {
            auto more = s->step();
            if (!more) FAIL(to_string(more.error()));
            if (!*more) return out;
            if (!out.empty()) out += "; ";
            for (size_t i = 0; i < s->column_count(); i++) out += (i ? "," : "") + format(s->column(i)).value_or("null");
        }
    }
};

}

TEST_CASE("reopened catalog: a table renamed, whose rows functions take and give", "[sql][reopened-catalog]")
{
    Reopened d;
    d.run({"create schema \"S s\"",
           "create table \"S s\".bt (a int primary key, b text)",
           "create table other (a int)",
           "create function f1(x int) returns setof \"S s\".bt language sql begin atomic select * from \"S s\".bt where a = x; end",
           "create function f2(x \"S s\".bt, y other) returns int language sql as 'select x.a + y.a'",
           "create function f2(x other, y other) returns int language sql as 'select x.a * y.a'",
           "create function f3(x \"S s\".bt) returns \"S s\".bt language plpgsql as 'begin return x; end'",
           "insert into \"S s\".bt values (3, 'x')",
           "insert into other values (4)",
           "alter table \"S s\".bt rename to \"b\"\"t 2\""});
    CHECK(d.ask("select * from f1(3)") == "3,x");
    CHECK(d.ask("select f2(w, o) from \"S s\".\"b\"\"t 2\" w, other o") == "7");
    CHECK(d.ask("select f2(o, o) from other o") == "16");
    CHECK(d.ask("select (f3(w)).b from \"S s\".\"b\"\"t 2\" w") == "x");
    CHECK(d.ask("select count(*) from pg_proc where proname in ('f1', 'f2', 'f3')") == "4");
    // Which of the two it depends on, the table or its rows' type, is known again.
    d.run({"create function f4() returns setof other language sql begin atomic select * from other; end",
           "create function f5() returns setof other language sql as 'select * from other'"});
    auto r = d.db->exec("drop table other");
    REQUIRE_FALSE(r);
    const std::string why = to_string(r.error());
    CHECK(why.find("f4() depends on table other") != std::string::npos);
    CHECK(why.find("f5() depends on type other") != std::string::npos);
    d.again();
    r = d.db->exec("drop table other");
    REQUIRE_FALSE(r);
    CHECK(to_string(r.error()) == why);
    d.run({"drop function f4()", "drop function f5()"});
    // The other argument of the one, and both of the other.
    d.run({"alter table other rename to bt", "alter table bt rename to other", "alter table other rename to bt"});
    CHECK(d.ask("select f2(w, o) from \"S s\".\"b\"\"t 2\" w, bt o") == "7");
    CHECK(d.ask("select f2(o, o) from bt o") == "16");
    d.run({"drop function f2(bt, bt)", "drop function f2(\"S s\".\"b\"\"t 2\", bt)", "drop table bt"});
    CHECK(d.ask("select count(*) from pg_proc where proname = 'f2'") == "0");
}

TEST_CASE("reopened catalog: a constraint and a unique index of one name", "[sql][reopened-catalog]")
{
    Reopened d;
    d.run({"create table t (a int primary key, b int unique, c int, s text, constraint ck check (c > 0))",
           "create unique index tu on t (c)",
           "alter index tu rename to ck",
           "alter table t rename constraint ck to ck2",
           "insert into t values (1, 1, 1, 'x')"});
    CHECK(d.refused("insert into t values (2, 2, 1, 'x')") == "23505");
    // The table is written anew. A key that it does not have had taken a container, which
    // was read as the one of its large values.
    d.run({"alter table t drop constraint t_b_key",
           "insert into t values (2, 1, 2, repeat('large', 100000))"});
    CHECK(d.ask("select a, b, c, length(s) from t order by a") == "1,1,1,1; 2,1,2,500000");
    CHECK(d.refused("insert into t values (3, 3, 2, 'x')") == "23505");
    CHECK(d.refused("insert into t values (3, 3, 0, 'x')") == "23514");

    // The constraint goes, and the index stays: in this session too.
    d.run({"alter table t rename constraint ck2 to ck"});
    REQUIRE(d.db->exec("alter table t drop constraint ck"));
    CHECK(d.refused("insert into t values (3, 3, 2, 'x')") == "23505");
    d.run({"insert into t values (3, 3, 0, 'x')"});
    // An index's name is no constraint's.
    CHECK(d.refused("alter table t drop constraint ck") == "42704");
    d.run({"alter table t add constraint ck check (b > 0)",
           "alter table t drop constraint ck",
           "alter table t add constraint ck foreign key (b) references t (a)"});
    CHECK(d.refused("insert into t values (4, 9, 5, 'x')") == "23503");
    CHECK(d.refused("insert into t values (4, 1, 0, 'x')") == "23505");
}

TEST_CASE("reopened catalog: a type is no member of itself", "[sql][reopened-catalog]")
{
    Reopened d;
    d.run({"create type a as (x int)",
           "create type b as (y a)",
           "create type c as (y b[], z int)",
           "create type r as range (subtype = b)",
           "create type d as (y r)",
           "create type e as (y r_multirange[])",
           "create table t (v c, w e)"});
    for (const char* s: {"alter type a add attribute z a", "alter type a add attribute z a[]", "alter type a add attribute z b",
                         "alter type a add attribute z c", "alter type a add attribute z r", "alter type a add attribute z r[]",
                         "alter type a add attribute z r_multirange", "alter type a add attribute z d", "alter type a add attribute z e[]",
                         "alter type a add attribute i int, add attribute z b"}) {
        CHECK(d.refused(s) == "42P16");
    }
    d.run({"create type a2 as (x int)", "create type b2 as (y a2)"});
    CHECK(d.refused("alter type a2 alter attribute x type b2") == "42P16");
    // What does not have it may be its member, more than once.
    d.run({"alter type b add attribute z a2", "alter type b add attribute z2 a2[]", "alter type c add attribute q b"});
    CHECK(d.ask("select ((row(row(7), row(8), null)::b).z).x") == "8");
}

TEST_CASE("reopened catalog: a collation whose name is a word of SQL", "[sql][reopened-catalog]")
{
    Reopened d;
    d.run({"create schema \"order\"",
           "create collation \"default\" (provider = icu, locale = 'und', deterministic = false)",
           "create collation \"order\".\"select\" from \"C\"",
           "create collation \"A \"\" b\" (provider = icu, locale = 'en')",
           "create table t (a text collate \"order\".\"select\", b text collate \"A \"\" b\")",
           "insert into t values ('b', 'b'), ('a', 'a')",
           "create collation other (provider = icu, locale = 'en')",
           "alter collation other rename to \"table\""});
    CHECK(d.ask("select a, b from t order by a, b collate \"table\"") == "a,a; b,b");
}
