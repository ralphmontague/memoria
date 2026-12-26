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

// The incremental materialized views (docs/sql-datalog-views-design.md, 12). The laws:
//  - V2: after each statement a view kept by the circuit has the rows of the same view computed,
//    whatever changed its tables and however it was rolled back, on each kind of store;
//  - V3: a view made, dropped or filled again changes no other;
//  - V4: after a restart the first write goes on from what the store has;
//  - each refusal says its code, its place and the way round.

#include <memoria/sql/database.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>
#include <unistd.h>

using namespace memoria;
using namespace memoria::sql;

namespace {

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

void exec(Database& db, const std::string& text)
{
    auto r = db.exec(text);
    if (!r) {
        FAIL(text + ": " + to_string(r.error()));
    }
}

struct Refused {
    std::string state, message, detail, hint, at;
};
Refused refused(Database& db, const std::string& text)
{
    auto r = db.exec(text);
    if (r) {
        FAIL("taken: " + text);
    }
    const int pos = sql_position(r.error());
    return {std::string(sqlstate(r.error())), sql_message(r.error()), sql_detail(r.error()), sql_hint(r.error()), pos ? text.substr(size_t(pos - 1), 12) : std::string()};
}

struct TempFile {
    std::string path;
    explicit TempFile(std::string_view tag):
        path((std::filesystem::temp_directory_path() / std::format("memoria_incremental_{}_{}.db", tag, ::getpid())).string())
    {
        std::filesystem::remove(path);
    }
    ~TempFile() { std::filesystem::remove(path); }
};

constexpr StoreKind Kinds[] = {StoreKind::memory, StoreKind::oltp, StoreKind::swmr};
const char* name_of(StoreKind k) { return k == StoreKind::memory ? "memory" : k == StoreKind::oltp ? "oltp" : "swmr"; }

const char* const Reach = "DATALOG $$ .table roads(a, b) .decl reach(a: number, b: number) .output reach "
                          "reach(a, b) :- roads(a, b). reach(a, c) :- reach(a, b), roads(b, c). $$";

// A view and the same program computed: the differences between them, none if all is well.
std::string differs(Database& db, const std::string& view, const std::string& computed)
{
    const std::string r = rows(db, std::format("SELECT (SELECT count(*) FROM (TABLE {0} EXCEPT ALL TABLE {1}) x), "
                                               "(SELECT count(*) FROM (TABLE {1} EXCEPT ALL TABLE {0}) x)", view, computed));
    return r == "0,0" ? std::string() : std::format("{}: {} (rows too many, rows missing)", view, r);
}

}   // namespace

TEST_CASE("incremental views: a view follows its tables", "[sql][incremental-views]")
{
    for (const StoreKind kind: Kinds) {
        INFO(name_of(kind));
        TempFile file(name_of(kind));
        auto db = Database::open(file.path, kind);
        REQUIRE(db);
        exec(*db, "CREATE TABLE roads(a int NOT NULL, b bigint NOT NULL, note text)");
        exec(*db, "INSERT INTO roads VALUES (1, 2, 'x'), (2, 3, NULL), (2, 3, 'x')");
        exec(*db, std::format("CREATE MATERIALIZED VIEW reach WITH (incremental = true) AS {}", Reach));
        const auto reach = [&] { return rows(*db, "SELECT * FROM reach ORDER BY a, b"); };
        CHECK(reach() == "1,2 1,3 2,3");
        exec(*db, "INSERT INTO roads VALUES (3, 4, 'y')");
        CHECK(reach() == "1,2 1,3 1,4 2,3 2,4 3,4");
        // One of two equal rows goes: nothing changes. Then the other one.
        exec(*db, "DELETE FROM roads WHERE a = 2 AND note IS NULL");
        CHECK(reach() == "1,2 1,3 1,4 2,3 2,4 3,4");
        exec(*db, "DELETE FROM roads WHERE a = 2");
        CHECK(reach() == "1,2 3,4");
        exec(*db, "UPDATE roads SET note = 'z'");
        CHECK(reach() == "1,2 3,4");
        exec(*db, "UPDATE roads SET a = 2 WHERE a = 3");
        CHECK(reach() == "1,2 1,4 2,4");

        // In a transaction it is seen at once, and goes back with it.
        exec(*db, "BEGIN");
        exec(*db, "INSERT INTO roads VALUES (4, 5, '')");
        CHECK(reach() == "1,2 1,4 1,5 2,4 2,5 4,5");
        exec(*db, "SAVEPOINT s");
        exec(*db, "DELETE FROM roads WHERE a = 1");
        CHECK(reach() == "2,4 2,5 4,5");
        exec(*db, "ROLLBACK TO s");
        CHECK(reach() == "1,2 1,4 1,5 2,4 2,5 4,5");
        exec(*db, "INSERT INTO roads VALUES (5, 6, '')");
        CHECK(rows(*db, "SELECT count(*) FROM reach") == "10");
        exec(*db, "ROLLBACK");
        CHECK(reach() == "1,2 1,4 2,4");
        exec(*db, "INSERT INTO roads VALUES (4, 5, '')");
        CHECK(reach() == "1,2 1,4 1,5 2,4 2,5 4,5");

        exec(*db, "TRUNCATE roads");
        CHECK(reach() == "");
        exec(*db, "INSERT INTO roads SELECT g, g + 1, NULL FROM generate_series(1, 100) g");
        CHECK(rows(*db, "SELECT count(*), min(a), max(b) FROM reach") == "5050,1,101");
        // The view is a table like any other to who reads it, and has indexes.
        exec(*db, "CREATE UNIQUE INDEX reach_ab ON reach(a, b)");
        exec(*db, "DELETE FROM roads WHERE a = 50");
        CHECK(rows(*db, "SELECT b FROM reach WHERE a = 48 ORDER BY b") == "49 50");
        CHECK(rows(*db, "SELECT relkind, reloptions FROM pg_class WHERE relname = 'reach'") == "m,{incremental=true}");
        CHECK(refused(*db, "INSERT INTO reach VALUES (1, 1)").state == "42809");
        exec(*db, "DROP TABLE roads CASCADE");
        CHECK(rows(*db, "SELECT count(*) FROM pg_class WHERE relname = 'reach'") == "0");
    }
}

TEST_CASE("incremental views: a unique index of a view holds", "[sql][incremental-views]")
{
    for (const StoreKind kind: Kinds) {
        INFO(name_of(kind));
        TempFile file(name_of(kind));
        auto db = Database::open(file.path, kind);
        REQUIRE(db);
        exec(*db, "CREATE TABLE e(a int NOT NULL, b int NOT NULL)");
        exec(*db, "INSERT INTO e VALUES (1, 2), (2, 3)");
        exec(*db, "CREATE MATERIALIZED VIEW k WITH (incremental = true) AS DATALOG $$.table e(a, b) .decl r(a: number, b: number) "
                  ".output r r(a, b) :- e(a, b).$$");
        exec(*db, "CREATE UNIQUE INDEX k_a ON k(a)");
        exec(*db, "CREATE UNIQUE INDEX k_b ON k((b * 2))");
        const auto k = [&] { return rows(*db, "SELECT * FROM k ORDER BY a, b"); };
        const auto r = refused(*db, "INSERT INTO e VALUES (3, 4), (1, 5)");
        CHECK(r.state == "23505");
        CHECK(r.message == "duplicate key value violates unique constraint \"k_a\"");
        CHECK(r.detail == "Key (a)=(1) would be in two rows of the incremental view \"k\".");
        CHECK(refused(*db, "INSERT INTO e VALUES (3, 2)").state == "23505");
        CHECK(k() == "1,2 2,3");
        CHECK(rows(*db, "SELECT count(*) FROM e") == "2");
        // The keys change places: no two rows have one at the end.
        exec(*db, "UPDATE e SET a = 3 - a");
        CHECK(k() == "1,3 2,2");
        exec(*db, "UPDATE e SET b = 5 - b");
        CHECK(k() == "1,2 2,3");
        exec(*db, "INSERT INTO e VALUES (3, 4)");
        CHECK(k() == "1,2 2,3 3,4");
        CHECK(rows(*db, "SELECT b FROM k WHERE a = 2") == "3");
    }
    // REFRESH looks at them as well.
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE e(a int, b int)");
    exec(*db, "CREATE MATERIALIZED VIEW m AS SELECT a, b FROM e");
    exec(*db, "CREATE UNIQUE INDEX m_a ON m(a)");
    exec(*db, "INSERT INTO e VALUES (1, 1), (2, 1), (NULL, 1), (NULL, 2)");
    exec(*db, "REFRESH MATERIALIZED VIEW m");
    exec(*db, "INSERT INTO e VALUES (1, 2)");
    const auto r = refused(*db, "REFRESH MATERIALIZED VIEW m");
    CHECK(r.state == "23505");
    CHECK(r.message == "could not create unique index \"m_a\"");
    CHECK(r.detail == "Key (a)=(1) is duplicated.");
    CHECK(rows(*db, "SELECT count(*) FROM m") == "4");
}

TEST_CASE("incremental views: after a restart the first write goes on", "[sql][incremental-views]")
{
    for (const StoreKind kind: Kinds) {
        INFO(name_of(kind));
        TempFile file(name_of(kind));
        {
            auto db = Database::open(file.path, kind);
            REQUIRE(db);
            exec(*db, "CREATE TABLE roads(a int NOT NULL, b int NOT NULL)");
            exec(*db, std::format("CREATE MATERIALIZED VIEW reach WITH (incremental) AS {}", Reach));
            exec(*db, "INSERT INTO roads VALUES (1, 2), (2, 3), (3, 1), (7, 8)");
        }
        for (const char* change: {"INSERT INTO roads VALUES (3, 4)", "DELETE FROM roads WHERE a = 2", "UPDATE roads SET b = 9 WHERE b = 8"}) {
            auto db = Database::open(file.path, kind);
            REQUIRE(db);
            exec(*db, std::format("CREATE TEMP VIEW now AS {}", Reach));
            CHECK(differs(*db, "reach", "now") == "");
            exec(*db, "BEGIN");                      // filled by a write that is taken back
            exec(*db, change);
            CHECK(differs(*db, "reach", "now") == "");
            exec(*db, "ROLLBACK");
            CHECK(differs(*db, "reach", "now") == "");
            exec(*db, change);
            CHECK(differs(*db, "reach", "now") == "");
            CHECK(rows(*db, "SELECT reloptions FROM pg_class WHERE relname = 'reach'") == "{incremental=true}");
        }
    }
}

namespace {

// What the random programs are made of: over e(a, b, w), n(id, name, v) and the partitioned p(k, x).
const std::map<std::string, std::string> Programs = {
    {"reach", ".table e(a, b) .decl r(a: number, b: number) .output r r(a, b) :- e(a, b). r(a, c) :- r(a, b), e(b, c)."},
    {"sinks", ".table e(a, b) .table n(id) .decl s(x: number) .output s s(x) :- n(x), !e(x, _), e(_, x)."},
    {"heavy", ".table e(a, b, w or 0) .decl h(a: number, n: number, t: number) .output h "
              "h(a, n, t) :- e(a, _, _), n = count : { e(a, _, _) }, t = sum w : { e(a, _, w) }, n > 1."},
    {"named", ".table e(b, a) .table n(id, name or \"nobody\") .decl k(x: symbol, y: symbol) .output k "
              "k(x, y) :- e(b, a), n(a, x), n(b, y). k(\"none\", \"none\") :- !e(_, _)."},
    {"value", ".table n(id, v not null) .decl m(v: float) .output m m(v) :- v = max x : { n(_, x) }. m(0.5)."},
    {"parts", ".table p(x, k) .table e(a, b, w not null) .decl q(k: number, w: number) .output q q(k, w) :- p(x, k), e(x, _, w). q(k, -1) :- p(_, k), k > 15."},
    {"twice", ".table e(a, b) .table e as f(b as x, w not null) .decl t(a: number, w: number) .output t t(a, w) :- e(a, b), f(b, w), a != b."},
    // Over other views: one that is kept, and one that is computed.
    {"round", ".table reach(b, a) .decl c(x: number) .output c c(x) :- reach(x, x)."},
    {"degree", ".table links(a) .decl d(a: number, n: number) .output d d(a, n) :- links(a), n = count : { links(_) }."},
};

// Indexes on some of them: a key of one row, by itself and by an expression, and not a key.
const std::map<std::string, std::vector<std::string>> Indexes = {
    {"heavy", {"UNIQUE INDEX ON heavy(a)", "UNIQUE INDEX ON heavy((a + 1))", "INDEX ON heavy(n)"}},
    {"degree", {"UNIQUE INDEX ON degree(a)", "UNIQUE INDEX ON degree((-a))"}},
    {"named", {"INDEX ON named(x)"}},
    {"twice", {"UNIQUE INDEX ON twice(w, a)"}},
};

struct Random {
    std::mt19937_64 gen;
    int upto(int n) { return int(gen() % uint64_t(n)); }
    template <typename T>
    const T& of(const std::vector<T>& v) { return v[gen() % v.size()]; }
};

std::string change(Random& r)
{
    const auto k = [&] { return std::to_string(r.upto(8)); };
    const auto w = [&] { return r.upto(4) ? std::to_string(r.upto(3)) : std::string("NULL"); };
    switch (r.upto(17)) {
        case 0: case 1: case 2: return std::format("INSERT INTO e(a, b, w) VALUES ({}, {}, {}), ({}, {}, {})", k(), k(), w(), k(), k(), w());
        case 3: return std::format("INSERT INTO e(a, b, w) SELECT b, a, w FROM e WHERE a < {}", k());
        case 4: case 5: return std::format("DELETE FROM e WHERE a = {}", k());
        case 6: return std::format("UPDATE e SET b = b + 1 WHERE b = {}", k());
        case 7: return std::format("UPDATE e SET w = {} WHERE a = {}", w(), k());
        case 8: case 9: return std::format("INSERT INTO n VALUES ({}, {}, {})", k(), r.upto(3) ? std::format("'n{}'", k()) : "NULL", r.upto(3) ? k() + ".25" : "NULL");
        case 10: return std::format("UPDATE n SET id = id + 1, v = -v WHERE id >= {}", k());
        case 11: return std::format("DELETE FROM n WHERE id = {}", k());
        case 12: return std::format("INSERT INTO p VALUES ({}, {}), ({}, {})", r.upto(20), k(), r.upto(20), k());
        case 13: return std::format("UPDATE p SET k = k + 7 WHERE x = {} AND k < 13", k());
        case 14: return std::format("DELETE FROM p WHERE k = {}", r.upto(20));
        case 15: return r.upto(6) ? "INSERT INTO n SELECT max(id) + 1, 'more', 1 FROM n HAVING count(*) > 0" : "TRUNCATE " + r.of<std::string>({"e", "n", "p"});
        default: return std::format("SELECT move({}, {})", k(), k());
    }
}

}   // namespace

TEST_CASE("incremental views: random programs under random changes", "[sql][incremental-views][law]")
{
    size_t compared = 0;
    // MEMORIA_TEST_SEEDS=from:to: others, and more of them.
    uint64_t from = 1, to = 12;
    if (const char* seeds = std::getenv("MEMORIA_TEST_SEEDS")) {
        std::sscanf(seeds, "%lu:%lu", &from, &to);
    }
    for (const StoreKind kind: Kinds) {
        for (uint64_t seed = from; seed <= to; seed++) {
            Random r{std::mt19937_64(seed * 100 + uint64_t(kind))};
            TempFile file(name_of(kind));
            std::optional<Database> db;
            const auto open = [&] {
                db.reset();
                auto o = Database::open(file.path, kind);
                REQUIRE(o);
                db.emplace(std::move(*o));
            };
            open();
            exec(*db, "CREATE TABLE e(pad int, a int NOT NULL, b int NOT NULL, w int)");
            exec(*db, "CREATE TABLE n(id int PRIMARY KEY, name text, v float8)");
            exec(*db, "CREATE TABLE p(k int NOT NULL, x int NOT NULL) PARTITION BY RANGE (k)");
            exec(*db, "CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (0) TO (10)");
            exec(*db, "CREATE TABLE p2(x int NOT NULL, k int NOT NULL)");       // its columns in another order
            exec(*db, "ALTER TABLE p ATTACH PARTITION p2 FOR VALUES FROM (10) TO (40)");
            exec(*db, "CREATE VIEW links AS DATALOG $$ .table e(a, b) .decl l(a: number) .output l l(a) :- e(a, b), a < b. $$");
            exec(*db, "CREATE FUNCTION move(x int, y int) RETURNS void LANGUAGE plpgsql AS $$ BEGIN "
                      "UPDATE e SET a = y WHERE a = x; "
                      "BEGIN DELETE FROM e WHERE b = x; INSERT INTO n SELECT id, name, v FROM n; EXCEPTION WHEN unique_violation THEN "
                      "INSERT INTO e(a, b, w) VALUES (y, x, 1); END; "
                      "INSERT INTO p SELECT y, count(*) FROM reach; END $$");
            exec(*db, std::format("CREATE MATERIALIZED VIEW reach WITH (incremental = true) AS DATALOG $${}$$", Programs.at("reach")));
            for (const auto& [name, program]: Programs) {
                exec(*db, std::format("CREATE VIEW {}_c AS DATALOG $${}$$", name, program));
            }
            std::map<std::string, bool> there{{"reach", true}};
            std::vector<std::string> done;
            std::vector<int> points;
            bool block = false;
            const auto told = [&] {
                std::string s;
                for (const auto& d: done) s += d + ";\n";
                return s;
            };
            for (int i = 0; i < 60; i++) {
                std::string text;
                const int what = r.upto(20);
                std::vector<std::string> names;
                for (const auto& [n, p]: Programs) names.push_back(n);
                const std::string name = r.of(names);
                if (what == 0 && !block) text = "BEGIN";
                else if (what == 1 && block) text = "COMMIT";
                else if (what == 2 && block) text = "ROLLBACK";
                else if (what == 3 && block) text = std::format("SAVEPOINT s{}", points.size());
                else if (what == 4 && !points.empty()) text = std::format("ROLLBACK TO s{}", r.upto(int(points.size())));
                else if (what == 5 && !points.empty()) text = std::format("RELEASE s{}", r.upto(int(points.size())));
                else if (what >= 6 && what <= 8 && points.empty() && name != "reach") {
                    text = there[name] ? r.upto(3) ? std::format("DROP MATERIALIZED VIEW {}", name) : std::format("REFRESH MATERIALIZED VIEW {}", name)
                                       : std::format("CREATE MATERIALIZED VIEW {} WITH (incremental = true) AS DATALOG $${}$$", name, Programs.at(name));
                    if (const auto ix = Indexes.find(name); ix != Indexes.end() && text.starts_with("CREATE") && r.upto(2)) {
                        text += "; CREATE " + r.of(ix->second);
                    }
                }
                else if (what == 9 && !block) text = "";
                else if (what == 10 && points.empty()) {
                    text = rows(*db, "SELECT count(*) FROM pg_inherits WHERE inhrelid = 'p1'::regclass") == "1"
                               ? "ALTER TABLE p DETACH PARTITION p1"
                               : "ALTER TABLE p ATTACH PARTITION p1 FOR VALUES FROM (0) TO (10)";
                }
                else if (what == 11 && points.empty()) {
                    // The columns after it move up, for good or till the ROLLBACK.
                    text = rows(*db, "SELECT count(*) FROM pg_attribute WHERE attrelid = 'e'::regclass AND attname = 'pad'") == "1"
                               ? "ALTER TABLE e DROP COLUMN pad" : "ALTER TABLE e ADD COLUMN pad int DEFAULT 5";
                }
                else {
                    text = change(r);
                    // On OLTP a TRUNCATE does not go back to a savepoint.
                    if (!points.empty() && text.starts_with("TRUNCATE")) text = "DELETE FROM " + text.substr(9);
                }
                done.push_back(text.empty() ? "-- opened again" : text);
                if (text.empty()) {
                    open();
                }
                else {
                    const auto ok = db->exec(text);
                    INFO(name_of(kind) << ", " << seed << "\n" << told());
                    if (!ok) {
                        // A key there is already, a key without a partition: the statement did nothing, and a block goes back.
                        INFO(to_string(ok.error()));
                        const std::string state(sqlstate(ok.error()));
                        REQUIRE((state == "23505" || state == "23514"));
                        if (block) {
                            text = points.empty() ? "ROLLBACK" : std::format("ROLLBACK TO s{}", r.upto(int(points.size())));
                            done.push_back(text);
                            exec(*db, text);
                        }
                        else text.clear();
                    }
                    if (text == "BEGIN") block = true;
                    else if (text == "COMMIT" || text == "ROLLBACK") {
                        block = false;
                        points.clear();
                    }
                    else if (text.starts_with("SAVEPOINT")) points.push_back(i);
                    else if (text.starts_with("ROLLBACK TO")) points.resize(size_t(std::stoi(text.substr(13))) + 1);
                    else if (text.starts_with("RELEASE")) points.resize(size_t(std::stoi(text.substr(9))));
                }
                INFO(name_of(kind) << ", " << seed << "\n" << told());
                there.clear();
                for (const auto& [n, p]: Programs) {
                    there[n] = rows(*db, std::format("SELECT count(*) FROM pg_class WHERE relname = '{}'", n)) == "1";
                    if (there[n]) {
                        REQUIRE(differs(*db, n, n + "_c") == "");
                        compared++;
                    }
                }
            }
        }
    }
    CHECK(compared > 5000);
}

TEST_CASE("incremental views: sessions, triggers, partitions, refreshes", "[sql][incremental-views]")
{
    for (const StoreKind kind: Kinds) {
        INFO(name_of(kind));
        TempFile file(name_of(kind));
        auto db = Database::open(file.path, kind);
        REQUIRE(db);
        exec(*db, "CREATE TABLE roads(a int NOT NULL, b int NOT NULL)");
        exec(*db, std::format("CREATE VIEW now AS {}", Reach));
        exec(*db, std::format("CREATE MATERIALIZED VIEW reach WITH (incremental = true) AS {}", Reach));
        // Another session writes, and makes a view that the first one's writes then keep.
        Database other = db->session();
        exec(other, "INSERT INTO roads VALUES (1, 2), (2, 3)");
        CHECK(rows(*db, "SELECT count(*) FROM reach") == "3");
        exec(other, "CREATE MATERIALIZED VIEW ends WITH (incremental = true) AS DATALOG $$ .table reach(b) .decl e(b: number) .output e e(b) :- reach(b). $$");
        exec(*db, "INSERT INTO roads VALUES (3, 4)");
        CHECK(rows(other, "SELECT * FROM ends ORDER BY 1") == "2 3 4");
        // Its own temporary tables are not seen by the keeper, nor in its way.
        exec(*db, "CREATE TEMP TABLE t(a int)");
        exec(*db, "INSERT INTO t SELECT a FROM reach");
        CHECK(rows(*db, "SELECT count(*) FROM t") == "6");

        // A trigger writes to a table that a view reads; the statement that fires it reads the view.
        exec(*db, "CREATE TABLE log(n int)");
        exec(*db, "CREATE FUNCTION back() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
                  "IF new.b < 100 THEN INSERT INTO roads VALUES (new.b, new.a + 100); END IF; INSERT INTO log SELECT count(*) FROM reach; RETURN new; END $$");
        exec(*db, "CREATE TRIGGER back AFTER INSERT ON roads FOR EACH ROW EXECUTE FUNCTION back()");
        exec(*db, "INSERT INTO roads SELECT b, a FROM reach WHERE a = 1");
        CHECK(differs(*db, "reach", "now") == "");
        exec(*db, "DROP TRIGGER back ON roads");

        // REFRESH reads all again; what it had is as it was. A plain materialized view under one that is kept.
        const std::string before = rows(*db, "SELECT * FROM reach ORDER BY a, b");
        exec(*db, "REFRESH MATERIALIZED VIEW reach");
        CHECK(rows(*db, "SELECT * FROM reach ORDER BY a, b") == before);
        exec(*db, std::format("CREATE MATERIALIZED VIEW still AS {}", Reach));
        exec(*db, "CREATE MATERIALIZED VIEW over_still WITH (incremental = true) AS DATALOG $$ .table still(a, b) .decl o(a: number) .output o o(a) :- still(a, a). $$");
        exec(*db, "INSERT INTO roads VALUES (2, 1)");
        CHECK(rows(*db, "SELECT count(*) FROM reach WHERE a = 1 AND b = 1") == "1");
        exec(*db, "REFRESH MATERIALIZED VIEW still");
        CHECK(rows(*db, "SELECT (SELECT count(*) FROM over_still) = (SELECT count(*) FROM still WHERE a = b)") == "t");

        // Without data it is not kept until its first REFRESH, and none may read it.
        exec(*db, std::format("CREATE MATERIALIZED VIEW later WITH (incremental = true) AS {} WITH NO DATA", Reach));
        CHECK(rows(*db, "SELECT count(*) FROM later").starts_with("55000"));
        exec(*db, "INSERT INTO roads VALUES (60, 61)");
        exec(*db, "REFRESH MATERIALIZED VIEW later");
        CHECK(differs(*db, "later", "now") == "");
        exec(*db, "INSERT INTO roads VALUES (61, 62)");
        CHECK(differs(*db, "later", "now") == "");
        const auto r = refused(*db, "REFRESH MATERIALIZED VIEW reach WITH NO DATA");
        CHECK(r.state == "55000");
        CHECK(r.hint.find("\"ends\"") != std::string::npos);
        CHECK(differs(*db, "reach", "now") == "");
        exec(*db, "REFRESH MATERIALIZED VIEW later WITH NO DATA");
        exec(*db, "INSERT INTO roads VALUES (62, 63)");
        CHECK(differs(*db, "reach", "now") == "");

        // ALTER TABLE writes the rows again: nothing of what the views read changed.
        exec(*db, "ALTER TABLE roads ADD COLUMN c int NOT NULL DEFAULT 7");
        CHECK(differs(*db, "reach", "now") == "");
        exec(*db, "INSERT INTO roads VALUES (63, 64)");
        CHECK(differs(*db, "reach", "now") == "");
        exec(*db, "ALTER TABLE roads RENAME a TO \"From\"");
        exec(*db, "DELETE FROM roads WHERE \"From\" = 60");
        CHECK(differs(*db, "reach", "now") == "");
        CHECK(refused(*db, "ALTER TABLE roads ENABLE ROW LEVEL SECURITY").state == "0A000");
        exec(*db, "DELETE FROM roads WHERE b = 63");
        CHECK(differs(*db, "reach", "now") == "");
    }
}

TEST_CASE("incremental views: what is refused, and how it is said", "[sql][incremental-views]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(a int NOT NULL, n text NOT NULL)");
    exec(*db, "CREATE VIEW sqlview AS SELECT a FROM t");
    const auto create = [](std::string_view program) {
        return std::format("CREATE MATERIALIZED VIEW v WITH (incremental = true) AS DATALOG $${}$$", program);
    };
    auto r = refused(*db, "CREATE MATERIALIZED VIEW v WITH (incremental = true) AS SELECT a FROM t");
    CHECK(r.state == "0A000");
    CHECK(r.message == "an incremental materialized view is a Datalog program so far, and this is an SQL query");
    CHECK(refused(*db, create(".table t(a) .decl r(x: number) .output r r(x) :- t(x).") + " ORDER BY 1").state == "0A000");
    r = refused(*db, create(".table t(a, n) .decl r(x: number) .output r r(ord(n)) :- t(_, n)."));
    CHECK(r.state == "0A000");
    CHECK(r.at.starts_with("ord(n)"));
    r = refused(*db, create(".table t(a) .decl r(x: number, y: number) choice-domain x .output r r(x, y) :- t(x), t(y)."));
    CHECK(r.state == "0A000");
    CHECK(r.message.find("choice-domain") != std::string::npos);
    r = refused(*db, create(".table t(a) .decl r(x: number, y: number) .output r r(x, autoinc()) :- t(x)."));
    CHECK(r.state == "0A000");
    CHECK(refused(*db, "CREATE MATERIALIZED VIEW v WITH (incremental = maybe) AS SELECT 1").state == "22023");
    CHECK(refused(*db, "CREATE TABLE v(a int) WITH (incremental = true)").state == "22023");
    CHECK(rows(*db, "SELECT count(*) FROM pg_class WHERE relname = 'v'") == "0");
    exec(*db, "CREATE MATERIALIZED VIEW v WITH (incremental = false) AS SELECT a FROM t");
    exec(*db, "DROP MATERIALIZED VIEW v");

    // The memory it may take, and the time.
    exec(*db, "CREATE TABLE roads(a int NOT NULL, b int NOT NULL)");
    exec(*db, std::format("CREATE MATERIALIZED VIEW reach WITH (incremental = true) AS {}", Reach));
    exec(*db, "INSERT INTO roads VALUES (1, 2)");
    exec(*db, "SET incremental_work_mem = '8MB'");
    r = refused(*db, "INSERT INTO roads SELECT g, g + 1 FROM generate_series(2, 1500) g");
    CHECK(r.state == "53400");
    CHECK(r.message == "the incremental materialized views take more than incremental_work_mem, 8192 kB");
    CHECK(r.detail == "The view is \"reach\".");
    CHECK(rows(*db, "SELECT count(*) FROM roads") == "1");
    CHECK(rows(*db, "SELECT count(*) FROM reach") == "1");
    exec(*db, "RESET incremental_work_mem");
    exec(*db, "INSERT INTO roads VALUES (2, 1)");
    CHECK(rows(*db, "SELECT count(*) FROM reach") == "4");
    exec(*db, "SET statement_timeout = '200ms'");
    const auto from = std::chrono::steady_clock::now();
    CHECK(refused(*db, "INSERT INTO roads SELECT g, g + 1 FROM generate_series(3, 6000) g").state == "57014");
    CHECK(std::chrono::steady_clock::now() - from < std::chrono::seconds(5));
    exec(*db, "RESET statement_timeout");
    exec(*db, "DELETE FROM roads WHERE a = 2");
    CHECK(rows(*db, "SELECT * FROM reach") == "1,2");
}
