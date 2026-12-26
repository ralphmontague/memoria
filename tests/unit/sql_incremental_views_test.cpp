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
//  - V4: after a restart, or on a copy of the file, the first write goes on from what the store has: the circuit is not filled
//    from the tables again;
//  - each refusal says its code, its place and the way round.

#include <memoria/sql/database.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/value.hpp>

#include <memoria/api/common/ctr_ranges.hpp>
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/memoria.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <fstream>
#include <format>
#include <map>
#include <optional>
#include <random>
#include <sstream>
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

// MEMORIA_TEST_KEEP=dir: the statements up to a failure, one a line.
void keep(const std::string& name, const std::vector<std::string>& made, const std::vector<std::string>& done)
{
    if (const char* dir = std::getenv("MEMORIA_TEST_KEEP")) {
        std::ofstream to(std::filesystem::path(dir) / (name + ".sql"));
        for (const auto& d: made) to << d << '\n';
        for (const auto& d: done) to << d << '\n';
    }
}

// What the law V4 watches: whether the store has the circuit's state, as the last commit left it, and what it was used for.
struct State {
    bool there{};                                // the store has it, as far as is known
    bool plain{};                                // since the store was opened nothing but rows changed
    size_t taken{};

    static bool of_rows(const std::string& text)
    {
        if (text.contains("ALTER TABLE")) return false;
        for (const char* t: {"INSERT", "UPDATE", "DELETE", "SELECT", "BEGIN", "COMMIT", "ROLLBACK", "SAVEPOINT", "RELEASE"}) {
            if (text.starts_with(t)) return true;
        }
        return false;
    }
    // After each statement.
    void after(Database& db, const std::string& text)
    {
        plain = plain && of_rows(text);
        const std::string is = rows(db, "SELECT from_tables, from_state, unused FROM memoria_view_circuit");
        INFO("the circuit: " << is);
        if (there && plain && !is.empty()) {
            // Taken in a block that went back, it is taken once more.
            REQUIRE((is.starts_with("0,") && !is.starts_with("0,0") && is.ends_with(",NULL")));
        }
    }
    // Between transactions: whether the store has it now.
    bool has(Database& db) const
    {
        const std::string is = rows(db, "SELECT stored + journal > 0 FROM memoria_view_circuit");
        return is.empty() ? there && plain : is == "t";
    }
    // Before the store is closed.
    void closing(Database& db)
    {
        taken += rows(db, "SELECT from_state > 0 FROM memoria_view_circuit") == "t";
        there = has(db);
        plain = true;
    }
};

// A copy of the file, as after a crash, is opened, and rows of it change: `check` says what is to hold then.
void on_a_copy(Database& db, const std::string& path, StoreKind kind, const State& state, const std::string& change, const std::function<void(Database&)>& check)
{
    if (kind == StoreKind::memory) exec(db, "CHECKPOINT");
    struct Copy {
        std::string path;
        ~Copy() { std::filesystem::remove(path); }
    } copy{path + ".copy"};
    std::filesystem::copy_file(path, copy.path, std::filesystem::copy_options::overwrite_existing);
    State then{state.has(db), true};
    auto c = Database::open(copy.path, kind);
    REQUIRE(c);
    const bool ok = bool(c->exec(change));       // or a key there is already
    INFO("on a copy: " << change << (ok ? "" : ", refused"));
    then.after(*c, change);
    check(*c);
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
            CHECK(rows(*db, "SELECT from_tables, from_state, unused, stored + journal > 0 FROM memoria_view_circuit") == "0,1,NULL,t");
            CHECK(rows(*db, "SELECT reloptions FROM pg_class WHERE relname = 'reach'") == "{incremental=true}");
        }
    }
}

namespace {

// What the random programs are made of: over e(a, b, w), n(id, name, v), the partitioned p(k, x) and t(d, at, m, u, yes), which has
// SQL's types.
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
    {"days", ".table t(d, yes or \"no\") .type day <: date .decl s(d: day, yes: boolean, n: number) .output s "
             "s(d + 1, y, n) :- t(d, y), n = count : { t(d, _) }, d >= \"2026-01-03\". s(d, \"true\", 0) :- d = max x : { t(x, \"true\") }."},
    {"late", ".table t(at not null) .decl l(a: timestamptz, us: number) .output l "
             "l(a, b - a) :- t(a), t(b), a < b, b - a <= 7200000000, a != \"2026-01-01 03:00+03\"."},
    {"money", ".table t(m or \"0.0\", u not null) .decl q(m: numeric, u: uuid) .output q "
              "q(m, u) :- t(m, u), m != \"1.50\". q(\"2.500\", \"A0000000-0000-0000-0000-000000000001\") :- !t(_, _)."},
    // One of the same types, that is kept or not.
    {"payer", ".table money_v(u, m) .table t(m not null, d) .decl q(u: uuid, d: date) .output q q(u, d) :- money_v(u, m), t(m, d)."},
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
    const auto t = [&] {
        return std::format("('2026-01-0{}', {}, {}, {}, {})", r.upto(6) + 1, r.upto(4) ? std::format("timestamptz '2026-01-01 00:00+00' + interval '{} min'", r.upto(6) * 60) : "NULL",
                           r.of<std::string>({"1.5", "1.50", "0", "0.00", "2.5", "NULL", "-3", "'NaN'", "1e30"}),
                           r.upto(4) ? std::format("'a0000000-0000-0000-0000-00000000000{}'", r.upto(4)) : "NULL", r.of<std::string>({"true", "false", "NULL"}));
    };
    switch (r.upto(22)) {
        case 17: case 18: return std::format("INSERT INTO t VALUES {}, {}", t(), t());
        case 19: return std::format("UPDATE t SET m = m * 1.0, at = at + interval '1 hour', yes = NOT yes WHERE d = '2026-01-0{}'", r.upto(6) + 1);
        case 20: return std::format("DELETE FROM t WHERE d = '2026-01-0{}'", r.upto(6) + 1);
        case 21: return std::format("UPDATE t SET d = d + 1, m = trim_scale(m) WHERE u < 'a0000000-0000-0000-0000-00000000000{}'", r.upto(4));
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

// A computed view asked by the values of some of its columns (docs/sql-datalog-views-design.md, 16) gives what the same condition
// takes of all its rows, `coalesce(x)` being none that is passed on. How many of the questions were asked of the program.
size_t ask(Database& db, Random& r, const std::string& name)
{
    const std::string view = name + "_c";
    std::vector<std::string> columns;
    std::istringstream has(rows(db, std::format("SELECT attname FROM pg_attribute WHERE attrelid = '{}'::regclass AND attnum > 0 ORDER BY attnum", view)));
    for (std::string c; has >> c;) {
        if (r.upto(2)) columns.push_back(c);
    }
    if (columns.empty()) return 0;
    std::string cols, asks, tests;
    for (const auto& c: columns) {
        cols += (cols.empty() ? "" : ", ") + c;
        asks += (asks.empty() ? "x." : " AND x.") + c + " = k." + c;
        tests += (tests.empty() ? "coalesce(x." : " AND coalesce(x.") + c + ") = k." + c;
    }
    const auto same = [&](const std::string& a, const std::string& b) {
        INFO(a);
        REQUIRE(rows(db, std::format("SELECT count(*) FROM (({0} EXCEPT ALL {1}) UNION ALL ({1} EXCEPT ALL {0})) d", a, b)) == "0");
    };
    const std::string some = std::format("(SELECT DISTINCT {0} FROM {1} ORDER BY {0} LIMIT {2} OFFSET {3}) k", cols, view, r.upto(4) + 1, r.upto(3));
    const std::string all = std::format("SELECT k.*, x.* FROM {}, {} x WHERE {}", some, view, tests);
    same(std::format("SELECT k.*, x.* FROM {}, LATERAL (SELECT * FROM {} x WHERE {}) x", some, view, asks), all);
    same(std::format("SELECT k.*, x.* FROM {} JOIN {} x ON {}", some, view, asks), all);
    // By constants: a row's values, or some that it need not have.
    std::string is, test;
    for (const auto& c: columns) {
        const std::string type = rows(db, std::format("SELECT atttypid::regtype FROM pg_attribute WHERE attrelid = '{}'::regclass AND attname = '{}'", view, c));
        std::string value = rows(db, std::format("SELECT {0}::text FROM {1} ORDER BY {0} LIMIT 1 OFFSET {2}", c, view, r.upto(3)));
        if (value.empty()) value = type == "uuid" ? "a0000000-0000-0000-0000-000000000009" : type == "boolean" ? "true" : type.starts_with("timestamp") || type == "date" ? "2026-01-03" : "3";
        is += std::format("{}{} = '{}'::{}", is.empty() ? "" : " AND ", c, value, type);
        test += std::format("{}coalesce({}) = '{}'::{}", test.empty() ? "" : " AND ", c, value, type);
    }
    const std::string one = std::format("SELECT * FROM {} WHERE {}", view, is);
    same(one, std::format("SELECT * FROM {} WHERE {}", view, test));
    return rows(db, "EXPLAIN " + one).contains("asked by");
}

}   // namespace

TEST_CASE("incremental views: random programs under random changes", "[sql][incremental-views][law]")
{
    size_t compared = 0, asked = 0, taken = 0;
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
            State state;
            const auto open = [&] {
                if (db) state.closing(*db);
                db.reset();
                auto o = Database::open(file.path, kind);
                REQUIRE(o);
                db.emplace(std::move(*o));
            };
            open();
            std::vector<std::string> made, done;
            const auto make = [&](const std::string& text) {
                exec(*db, text);
                made.push_back(text);
            };
            make("CREATE TABLE e(pad int, a int NOT NULL, b int NOT NULL, w int)");
            make("CREATE TABLE n(id int PRIMARY KEY, name text, v float8)");
            make("CREATE TABLE p(k int NOT NULL, x int NOT NULL) PARTITION BY RANGE (k)");
            make("CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (0) TO (10)");
            make("CREATE TABLE p2(x int NOT NULL, k int NOT NULL)");       // its columns in another order
            make("ALTER TABLE p ATTACH PARTITION p2 FOR VALUES FROM (10) TO (40)");
            make("CREATE TABLE t(d date NOT NULL, at timestamptz, m numeric(40, 2), u uuid, yes boolean)");
            if (seed % 2) make("ALTER TABLE t ALTER COLUMN m TYPE numeric");     // 1.5 beside 1.50
            if (seed % 3) make("CREATE INDEX ON e(a); CREATE INDEX ON e(b, w); CREATE INDEX ON p(k); CREATE INDEX ON t(m); CREATE INDEX ON t(d)");
            make(std::format("CREATE VIEW money_v AS DATALOG $${}$$", Programs.at("money")));
            make("CREATE VIEW links AS DATALOG $$ .table e(a, b) .decl l(a: number) .output l l(a) :- e(a, b), a < b. $$");
            make("CREATE FUNCTION move(x int, y int) RETURNS void LANGUAGE plpgsql AS $$ BEGIN "
                      "UPDATE e SET a = y WHERE a = x; "
                      "BEGIN DELETE FROM e WHERE b = x; INSERT INTO n SELECT id, name, v FROM n; EXCEPTION WHEN unique_violation THEN "
                      "INSERT INTO e(a, b, w) VALUES (y, x, 1); END; "
                      "INSERT INTO p SELECT y, count(*) FROM reach; END $$");
            make(std::format("CREATE MATERIALIZED VIEW reach WITH (incremental = true) AS DATALOG $${}$$", Programs.at("reach")));
            for (const auto& [name, program]: Programs) {
                make(std::format("CREATE VIEW {}_c AS DATALOG $${}$$", name, program));
            }
            std::map<std::string, bool> there{{"reach", true}};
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
                keep(std::format("programs_{}_{}", name_of(kind), seed), made, done);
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
                state.after(*db, text.empty() ? "SELECT" : text);
                there.clear();
                for (const auto& [n, p]: Programs) {
                    there[n] = rows(*db, std::format("SELECT count(*) FROM pg_class WHERE relname = '{}'", n)) == "1";
                    if (there[n]) {
                        REQUIRE(differs(*db, n, n + "_c") == "");
                        compared++;
                    }
                }
                asked += ask(*db, r, r.of(names));
                if (!block && r.upto(8) == 0) {
                    on_a_copy(*db, file.path, kind, state, change(r), [&](Database& c) {
                        for (const auto& [n, is]: there) {
                            if (is) REQUIRE(differs(c, n, n + "_c") == "");
                        }
                    });
                }
            }
            taken += state.taken;
            if (const char* dir = std::getenv("MEMORIA_TEST_KEEP")) std::filesystem::remove(std::filesystem::path(dir) / std::format("programs_{}_{}.sql", name_of(kind), seed));
        }
    }
    CHECK(compared > 400 * (to - from + 1));
    CHECK(asked > 40 * (to - from + 1));
    CHECK(taken > (to - from + 1) / 2);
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
    auto r = refused(*db, create(".table t(a, n) .decl r(x: number) .output r r(ord(n)) :- t(_, n)."));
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

// ---- V-c, V-d: SQL's own queries

namespace {

struct Out {
    std::string name;
    char type;                                   // i: int, t: text, f: float8, m: numeric
};
struct Rel {
    std::string name;
    std::vector<Out> columns;
};

// Queries of what V-c and V-d take, over the relations there are. Where equal values may look different, 1.0 and 1.00, a group shows
// one of them, not always the same: such keys are rounded.
class Queries {
public:
    Queries(Random& r, std::vector<Rel> rels): r_(r), rels_(std::move(rels)) {}

    struct Made {
        std::string text;
        std::vector<Out> columns;
    };
    Made query(int depth)
    {
        Made m;
        const int n = 1 + r_.upto(4);
        for (int i = 0; i < n; i++) {
            m.columns.push_back({std::format("c{}", i + 1), "iiitfm"[r_.upto(6)]});
        }
        m.text = select(m.columns, depth, false);
        if (r_.upto(4) == 0) {
            const auto op = r_.of<std::string>({"UNION", "INTERSECT", "INTERSECT ALL", "EXCEPT", "EXCEPT ALL"});
            m.text = std::format("({}) {} ({})", select(m.columns, depth, true), op, select(m.columns, depth, true));
        }
        while (r_.upto(4) == 0) {
            m.text += " UNION ALL " + select(m.columns, depth, false);
        }
        return m;
    }

private:
    Random& r_;
    std::vector<Rel> rels_;
    std::vector<Out> in_;                        // the columns there are, with their relations' names
    std::vector<Out> outer_;                     // and those of the query around
    int serial_{};
    int subqueries_{2};                          // that may still be made

    static std::string name_of(char type) { return type == 'i' ? "int" : type == 't' ? "text" : type == 'f' ? "float8" : "numeric"; }

    // `keys`: the rows are compared with others.
    std::string select(const std::vector<Out>& outs, int depth, bool keys)
    {
        const std::vector<Out> outer = std::exchange(in_, {});
        const int n = r_.upto(8) == 0 ? 0 : 1 + r_.upto(3);
        std::string from;
        std::vector<std::string> where;
        bool commas = false;                     // a JOIN after one does not see what is before it
        for (int i = 0; i < n; i++) {
            Rel rel = r_.of(rels_);
            const std::string as = std::format("x{}", serial_++);
            std::string text = rel.name;
            const bool lateral = i > 0 && !commas && subqueries_ > 0 && r_.upto(8) == 0;
            if (lateral) {
                subqueries_--;
                rel.columns = {{"c1", "itfm"[r_.upto(4)]}, {"c2", 'i'}};
                text = "LATERAL (" + inner([&] { return select(rel.columns, 0, false); }) + ")";
            }
            else if (depth > 0 && r_.upto(5) == 0) {
                const Made sub = query(depth - 1);
                text = "(" + sub.text + ")";
                rel.columns = sub.columns;
            }
            const std::vector<Out> before = in_;
            std::vector<Out> own;
            for (const auto& c: rel.columns) {
                own.push_back({as + "." + c.name, c.type});
            }
            in_.append_range(own);
            if (i == 0) {
                from = std::format(" FROM {} AS {}", text, as);
                continue;
            }
            std::string on = link(before, own);
            if (!commas && r_.upto(2)) {
                const auto kind = r_.of<std::string>({"JOIN", "JOIN", "LEFT JOIN", "LEFT JOIN", "RIGHT JOIN", "FULL JOIN"});
                const bool plain = lateral && kind != "JOIN" && kind != "LEFT JOIN";
                on += r_.upto(4) == 0 ? " AND " + cond(1) : "";
                from += std::format(" {} {} AS {} ON {}", plain ? "JOIN" : kind, text, as, on);
            }
            else {
                commas = true;
                from += std::format(", {} AS {}", text, as);
                where.push_back(on);
            }
        }
        while (r_.upto(2)) {
            where.push_back(cond(2));
        }
        std::string s = "SELECT ", end;
        const int how = r_.upto(10);
        if (how < 3 && n) {
            // Groups: some of the columns are keys, the others are made of aggregates.
            const bool whole = r_.upto(4) == 0;
            std::string by;
            for (size_t i = 0; i < outs.size(); i++) {
                const bool key = !whole && r_.upto(2);
                if (key) {
                    by += std::format("{}{}", by.empty() ? "" : ", ", i + 1);
                }
                const auto x = key ? same_look(outs[i].type, expr(outs[i].type, 1)) : aggregate(outs[i].type);
                s += std::format("{}{} AS {}", i ? ", " : "", key || !keys ? x : same_look(outs[i].type, x), outs[i].name);
            }
            end = by.empty() ? "" : " GROUP BY " + by;
            if (r_.upto(4) == 0) {
                const char type = "itfm"[r_.upto(4)];
                end += std::format(" HAVING {} {} {}", aggregate(type), r_.of<std::string>({"<=", ">", "="}), aggregate(type));
            }
        }
        else {
            const bool distinct = how == 3;
            s += distinct ? "DISTINCT " : "";
            for (size_t i = 0; i < outs.size(); i++) {
                const auto x = typed(outs[i].type);
                s += std::format("{}{} AS {}", i ? ", " : "", distinct || keys ? same_look(outs[i].type, x) : x, outs[i].name);
            }
        }
        s += from;
        for (size_t i = 0; i < where.size(); i++) {
            s += (i ? " AND " : " WHERE ") + where[i];
        }
        in_ = outer;
        return s + end;
    }

    // Equal values look the same.
    static std::string same_look(char type, const std::string& x)
    {
        return type == 'm' ? std::format("round(({})::numeric, 2)", x) : type == 'f' ? std::format("(({})::float8 + 0)", x) : std::format("({})::{}", x, name_of(type));
    }

    // A query in this one: it sees what this one has.
    template <typename Fn>
    std::string inner(Fn&& make)
    {
        const std::vector<Out> outer = outer_, in = in_;
        outer_.append_range(in_);
        const std::string s = make();
        outer_ = outer;
        in_ = in;
        return s;
    }

    std::string aggregate(char type)
    {
        // Of this query: one over the outer columns only would be of the outer.
        const std::vector<Out> outer = std::exchange(outer_, {});
        const int left = std::exchange(subqueries_, 0);
        const char of = "iitfm"[r_.upto(5)];
        const auto x = [&](char t) { return std::format("({})::{}", expr(t, 1), name_of(t)); };
        const auto look = [&](char t) { return same_look(t, expr(t, 1)); };
        const std::string filter = r_.upto(5) == 0 ? std::format(" FILTER (WHERE {})", cond(1)) : "";
        std::string s;
        switch (type) {
            case 'i':
                switch (r_.upto(8)) {
                    case 0: case 1: s = "count(*)" + filter; break;
                    case 2: s = std::format("count({}){}", x(of), filter); break;
                    case 3: s = std::format("count(DISTINCT {}){}", look(of), filter); break;
                    case 4: s = std::format("sum({}){}", x('i'), filter); break;
                    case 5: s = std::format("sum(DISTINCT {}){}", x('i'), filter); break;
                    case 6: s = std::format("{}({}){}", r_.upto(2) ? "min" : "max", x('i'), filter); break;
                    default: s = std::format("cardinality(array_agg({}){})", x(of), filter); break;
                }
                break;
            case 't':
                switch (r_.upto(5)) {
                    case 0: s = std::format("string_agg({0}, ',' ORDER BY {0}){1}", x('t'), filter); break;
                    case 1: s = std::format("string_agg(DISTINCT {}, ','){}", x('t'), filter); break;
                    case 2: s = std::format("CASE WHEN {}({}){} THEN 'y' ELSE 'n' END", r_.upto(2) ? "bool_or" : "bool_and", cond(0), filter); break;
                    default: s = std::format("{}({}){}", r_.upto(2) ? "min" : "max", x('t'), filter); break;
                }
                break;
            case 'f':
                switch (r_.upto(4)) {
                    case 0: s = std::format("avg({}){}", x('f'), filter); break;
                    case 1: s = std::format("sum(DISTINCT {}){}", look('f'), filter); break;
                    case 2: s = std::format("{}({}){}", r_.upto(2) ? "min" : "max", look('f'), filter); break;
                    default: s = std::format("sum({}){}", x('f'), filter); break;
                }
                break;
            default:
                switch (r_.upto(6)) {
                    case 0: s = std::format("avg({}){}", x('m'), filter); break;
                    case 1: s = std::format("avg({}){}", x('i'), filter); break;
                    case 2: s = std::format("avg(DISTINCT {}){}", look('m'), filter); break;
                    case 3: s = std::format("{}({}){}", r_.upto(2) ? "min" : "max", look('m'), filter); break;
                    case 4: s = std::format("round(var_samp({}){}, 3)", x('i'), filter); break;
                    default: s = std::format("sum({}){}", x('m'), filter); break;
                }
        }
        outer_ = outer;
        subqueries_ = left;
        return r_.upto(4) ? std::format("({})::{}", s, name_of(type)) : std::format("coalesce(({})::{}, {})", s, name_of(type), type == 't' ? "'-'" : "0");
    }

    // A subquery's FROM and WHERE, mostly with something of the outer's in it; its own columns are there after it.
    std::string rows_of(std::vector<Out>& own)
    {
        const Rel rel = r_.of(rels_);
        const std::string as = std::format("x{}", serial_++);
        in_.clear();
        for (const auto& c: rel.columns) {
            in_.push_back({as + "." + c.name, c.type});
        }
        own = in_;
        std::string s = std::format(" FROM {} AS {}", rel.name, as);
        const bool correlated = !outer_.empty() && r_.upto(4);
        if (correlated) {
            s += " WHERE " + link(outer_, own);
        }
        if (r_.upto(3) == 0) {
            s += (correlated ? " AND " : " WHERE ") + cond(1);
        }
        return s;
    }
    std::string subquery_value(char type)
    {
        subqueries_--;
        return inner([&] {
            std::vector<Out> own;
            if (r_.upto(8) == 0) {
                return std::format("(SELECT {})", expr(type, 1));
            }
            const auto from = rows_of(own);
            if (type == 'i' && r_.upto(4) == 0) {
                return std::format("cardinality(ARRAY(SELECT {}{}))", expr("itfm"[r_.upto(4)], 1), from);
            }
            return std::format("(SELECT {}{})", aggregate(type), from);
        });
    }
    std::string subquery_test()
    {
        subqueries_--;
        const char type = "iiitfm"[r_.upto(6)];
        const std::string x = std::format("({})::{}", expr(type, 1), name_of(type)), y = std::format("({})::int", expr('i', 1));
        return inner([&] {
            std::vector<Out> own;
            const auto from = rows_of(own);
            const auto one = [&](char t) { return std::format("({})::{}", expr(t, 1), name_of(t)); };
            switch (r_.upto(9)) {
                case 0: case 1: return std::format("EXISTS (SELECT 1{})", from);
                case 2: case 3: return std::format("NOT EXISTS (SELECT{})", from);
                case 4: return std::format("{} IN (SELECT {}{})", x, one(type), from);
                case 5: return std::format("{} NOT IN (SELECT {}{})", x, one(type), from);
                case 6: return std::format("({}, {}) {} (SELECT {}, {}{})", x, y, r_.upto(2) ? "IN" : "NOT IN", one(type), one('i'), from);
                case 7: return std::format("{} {} {} (SELECT {}{})", x, r_.of<std::string>({"<", ">=", "<>", "="}), r_.upto(2) ? "ANY" : "ALL", one(type), from);
                default: return std::format("{} IN (SELECT {}{})", x, aggregate(type), from);
            }
        });
    }

    // An equality of the two sides' columns, or of what is made of them.
    std::string link(const std::vector<Out>& a, const std::vector<Out>& b)
    {
        std::vector<std::pair<Out, Out>> all;
        for (const auto& x: a) {
            for (const auto& y: b) {
                if (x.type == y.type) all.emplace_back(x, y);
            }
        }
        if (all.empty()) {
            return std::format("length({}::text) = {}", a[0].name, b[0].type == 'i' ? b[0].name : std::format("length({}::text)", b[0].name));
        }
        auto [x, y] = r_.of(all);
        if (r_.upto(2)) std::swap(x, y);
        switch (r_.upto(6)) {
            case 0:
                if (x.type == 'i') return std::format("{} + 1 = {}", x.name, y.name);
                if (x.type == 't') return std::format("lower({}) = {}", x.name, y.name);
                return std::format("{} = -{}", x.name, y.name);
            case 1:
                if (x.type == 'i') return std::format("{}::numeric = {}", x.name, y.name);
                return std::format("{} = {} AND {}", x.name, y.name, cond(0));
            default: return std::format("{} = {}", x.name, y.name);
        }
    }

    std::string typed(char type) { return std::format("({})::{}", expr(type, 2), name_of(type)); }

    std::string expr(char type, int depth)
    {
        std::vector<std::string> names;
        for (const auto& c: in_) {
            if (c.type == type) names.push_back(c.name);
        }
        if (!outer_.empty() && r_.upto(4) == 0) {
            for (const auto& c: outer_) {
                if (c.type == type) names.push_back(c.name);
            }
        }
        if (depth > 0 && subqueries_ > 0 && r_.upto(8) == 0) return subquery_value(type);
        if (!names.empty() && (depth == 0 || r_.upto(3))) return r_.of(names);
        if (depth == 0 || r_.upto(5) == 0) {
            if (r_.upto(6) == 0) return "NULL::" + name_of(type);
            switch (type) {
                case 'i': return std::to_string(r_.upto(8));
                case 't': return std::format("'n{}'", r_.upto(4));
                case 'f': return std::format("{}.25::float8", r_.upto(8));
                default: return std::format("{}.{}0", r_.upto(4), r_.upto(5));
            }
        }
        const auto same = [&] { return expr(type, depth - 1); };
        const std::string t = type == 'i' ? "int" : type == 't' ? "text" : type == 'f' ? "float8" : "numeric";
        switch (r_.upto(7)) {
            case 0: return std::format("coalesce({}::{}, {})", same(), t, same());
            case 1: return std::format("CASE WHEN {} THEN {}::{} ELSE {} END", cond(depth - 1), same(), t, same());
            case 2: return std::format("nullif({}::{}, {})", same(), t, same());
            default: break;
        }
        switch (type) {
            case 'i': return r_.upto(3) ? std::format("({}::int {} {})", same(), r_.upto(2) ? "+" : "-", same()) : std::format("length({})", expr('t', depth - 1));
            case 't':
                switch (r_.upto(4)) {
                    case 0: return std::format("({}::text || {})", same(), same());
                    case 1: return std::format("upper({})", same());
                    case 2: return std::format("({})::int::text", expr('i', depth - 1));
                    default: return std::format("substr({}, 1, 1)", same());
                }
            case 'f': return r_.upto(2) ? std::format("({}::float8 * -0.5::float8)", same()) : std::format("({})::int::float8", expr('i', depth - 1));
            default: return r_.upto(2) ? std::format("({}::numeric + 1.50)", same()) : std::format("round(({})::numeric, 1)", same());
        }
    }

    std::string cond(int depth)
    {
        if (depth > 0 && subqueries_ > 0 && r_.upto(5) == 0) return subquery_test();
        const char type = "iiitfm"[r_.upto(6)];
        const auto x = [&] { return expr(type, depth ? 1 : 0); };
        if (depth > 0 && r_.upto(4) == 0) {
            switch (r_.upto(3)) {
                case 0: return std::format("NOT ({})", cond(depth - 1));
                case 1: return std::format("({} OR {})", cond(depth - 1), cond(depth - 1));
                default: return std::format("({} AND {})", cond(depth - 1), cond(depth - 1));
            }
        }
        const std::string t = type == 'i' ? "int" : type == 't' ? "text" : type == 'f' ? "float8" : "numeric";
        switch (r_.upto(8)) {
            case 0: return std::format("{}::{} IS NULL", x(), t);
            case 1: return std::format("{}::{} IS NOT NULL", x(), t);
            case 2: return std::format("{}::{} IS DISTINCT FROM {}", x(), t, x());
            case 3: if (type == 'i') return std::format("{} IN (1, {}, 5)", x(), r_.upto(8)); [[fallthrough]];
            case 4: if (type == 't') return std::format("{}::text LIKE 'n%'", x()); [[fallthrough]];
            default: return std::format("{}::{} {} {}", x(), t, r_.of<std::string>({"=", "=", "<", ">=", "<>"}), x());
        }
    }
};

// A Datalog program over a relation of SQL's, with its NULLs.
std::optional<Queries::Made> program_over(Random& r, const Rel& rel)
{
    std::string table = std::format(".table {}(", rel.name), decl = ".decl o(", vars;
    Queries::Made m;
    for (const auto& c: rel.columns) {
        if (c.type == 'm' || (!m.columns.empty() && r.upto(3) == 0)) continue;
        const std::string sep = m.columns.empty() ? "" : ", ";
        const std::string none = c.type == 'i' ? "-1" : c.type == 't' ? "\"none\"" : "-1.5";
        table += std::format("{}{} {}", sep, c.name, r.upto(2) ? "or " + none : "not null");
        decl += std::format("{}{}: {}", sep, c.name, c.type == 'i' ? "number" : c.type == 't' ? "symbol" : "float");
        vars += std::format("{}{}", sep, c.name);
        m.columns.push_back(c);
    }
    if (m.columns.empty()) return std::nullopt;
    m.text = std::format("DATALOG $${}) {}) .output o o({}) :- {}({}).$$", table, decl, vars, rel.name, vars);
    return m;
}

std::string change_values(Random& r)
{
    const auto k = [&] { return std::to_string(r.upto(8)); };
    const auto w = [&] { return r.upto(4) ? std::to_string(r.upto(6)) : std::string("NULL"); };
    const auto m = [&] { return r.upto(4) ? r.of<std::string>({"1.0", "1.00", "2.50", "-0.0", "0", "3"}) : std::string("NULL"); };
    const auto s = [&] { return r.upto(4) ? r.of<std::string>({"'n1'", "'N1'", "'n2'", "'n3'", "''", "'2'"}) : std::string("NULL"); };
    const auto f = [&] { return r.upto(4) ? r.of<std::string>({"0.25", "-0.0", "0", "'NaN'", "1.25", "-1.25"}) : std::string("NULL"); };
    switch (r.upto(18)) {
        case 0: case 1: case 2:
            return std::format("INSERT INTO e(a, b, w, m, s) VALUES ({0}, {1}, {2}, {3}, {4}), ({0}, {1}, {2}, {3}, {4}), ({5}, {6}, {7}, {8}, {9})",
                               k(), w(), w(), m(), s(), k(), w(), w(), m(), s());
        case 3: return std::format("INSERT INTO e(a, b, w, m, s) SELECT b, a, w, m, s FROM e WHERE a < 3 AND b < {}", r.upto(6));
        case 4: case 5: return std::format("DELETE FROM e WHERE a = {}", k());
        case 6: return std::format("UPDATE e SET b = b + 1 WHERE b = {}", k());
        case 7: return std::format("UPDATE e SET w = {}, m = {} WHERE a = {}", w(), m(), k());
        case 8: return std::format("UPDATE e SET s = {}, a = a WHERE a < {}", s(), k());
        case 9: case 10: return std::format("INSERT INTO n VALUES ({}, {}, {})", k(), s(), f());
        case 11: return std::format("UPDATE n SET id = id + 1, v = -v WHERE id >= {}", k());
        case 12: return std::format("DELETE FROM n WHERE id = {}", k());
        case 13: return std::format("INSERT INTO p VALUES ({}, {}), ({}, {})", r.upto(20), w(), r.upto(20), w());
        case 14: return std::format("UPDATE p SET k = k + 7 WHERE x = {} AND k < 13", k());
        case 15: return std::format("DELETE FROM p WHERE k = {}", r.upto(20));
        case 16: return r.upto(4) ? "UPDATE n SET name = upper(name)" : "TRUNCATE " + r.of<std::string>({"e", "n", "p"});
        default: return std::format("WITH d AS (DELETE FROM e WHERE w = {} RETURNING a, b, w, m, s) INSERT INTO e(a, b, w, m, s) SELECT * FROM d", k());
    }
}

// As differs(), by the rows' texts: 1.0 is not 1.00.
std::string differs_as_text(Database& db, const std::string& view, const std::string& computed)
{
    const std::string r = rows(db, std::format("SELECT (SELECT count(*) FROM (SELECT x::text FROM {0} x EXCEPT ALL SELECT x::text FROM {1} x) y), "
                                               "(SELECT count(*) FROM (SELECT x::text FROM {1} x EXCEPT ALL SELECT x::text FROM {0} x) y)", view, computed));
    return r == "0,0" ? std::string() : std::format("{}: {} (rows too many, rows missing)", view, r);
}

}   // namespace

TEST_CASE("incremental views: random SQL queries under random changes", "[sql][incremental-views][law]")
{
    size_t compared = 0, made = 0, with_rows = 0, taken = 0;
    uint64_t from = 1, to = 12;
    if (const char* seeds = std::getenv("MEMORIA_TEST_SEEDS")) {
        std::sscanf(seeds, "%lu:%lu", &from, &to);
    }
    for (const StoreKind kind: Kinds) {
        for (uint64_t seed = from; seed <= to; seed++) {
            Random r{std::mt19937_64(seed * 100 + 50 + uint64_t(kind))};
            TempFile file(name_of(kind));
            std::optional<Database> db;
            State state;
            const auto open = [&] {
                if (db) state.closing(*db);
                db.reset();
                auto o = Database::open(file.path, kind);
                REQUIRE(o);
                db.emplace(std::move(*o));
            };
            open();
            for (const char* text: {
                     "CREATE TABLE e(pad int, a int NOT NULL, b int, w int, m numeric, s text)",
                     "CREATE TABLE n(id int PRIMARY KEY, name text, v float8)",
                     "CREATE TABLE p(k int NOT NULL, x int) PARTITION BY RANGE (k)",
                     "CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (0) TO (10)",
                     "CREATE TABLE p2(x int, k int NOT NULL)",
                     "ALTER TABLE p ATTACH PARTITION p2 FOR VALUES FROM (10) TO (40)",
                     "INSERT INTO e VALUES (0, 1, 2, NULL, 1.0, 'n1'), (0, 1, 2, NULL, 1.00, 'n1'), (0, 2, 3, 1, NULL, 'N2')",
                     "INSERT INTO n VALUES (1, 'n1', 0.25), (2, 'n2', NULL)",
                     "INSERT INTO p VALUES (1, 2), (12, 1), (12, 1)",
                     "CREATE VIEW some AS SELECT a + 1 AS u, s, m FROM e WHERE w IS NOT NULL",
                     "CREATE VIEW links AS DATALOG $$ .table e(a, b not null) .decl l(a: number) .output l l(a) :- e(a, b), a < b. $$",
                 }) {
                exec(*db, text);
            }
            std::vector<Rel> always = {
                {"e", {{"a", 'i'}, {"b", 'i'}, {"w", 'i'}, {"m", 'm'}, {"s", 't'}}}, {"n", {{"id", 'i'}, {"name", 't'}, {"v", 'f'}}},
                {"p", {{"k", 'i'}, {"x", 'i'}}}, {"p2", {{"k", 'i'}, {"x", 'i'}}}, {"some", {{"u", 'i'}, {"s", 't'}, {"m", 'm'}}}, {"links", {{"a", 'i'}}}};
            std::map<std::string, std::vector<Out>> there;
            std::vector<std::string> done;
            std::vector<int> points;
            bool block = false;
            int next = 0;
            const auto told = [&] {
                std::string s;
                for (const auto& d: done) s += d + ";\n";
                return s;
            };
            for (int i = 0; i < 60; i++) {
                std::string text;
                const int what = r.upto(20);
                if (what == 0 && !block) text = "BEGIN";
                else if (what == 1 && block) text = "COMMIT";
                else if (what == 2 && block) text = "ROLLBACK";
                else if (what == 3 && block) text = std::format("SAVEPOINT s{}", points.size());
                else if (what == 4 && !points.empty()) text = std::format("ROLLBACK TO s{}", r.upto(int(points.size())));
                else if (what == 5 && !points.empty()) text = std::format("RELEASE s{}", r.upto(int(points.size())));
                else if (((what >= 6 && what <= 8) || i < 4) && points.empty() && there.size() < 6) {
                    std::vector<Rel> rels = always;
                    for (const auto& [name, columns]: there) rels.push_back({name, columns});
                    std::optional<Queries::Made> q;
                    if (r.upto(4) == 0) q = program_over(r, r.of(rels));
                    if (!q) q = Queries(r, rels).query(1);
                    const std::string name = std::format("q{}", next++);
                    text = std::format("CREATE VIEW {0}_c AS {1}; CREATE MATERIALIZED VIEW {0} WITH (incremental = true) AS {1}", name, q->text);
                    there[name] = q->columns;
                    made++;
                }
                else if (what >= 6 && what <= 8 && points.empty() && !there.empty()) {
                    const auto& name = std::next(there.begin(), r.upto(int(there.size())))->first;
                    text = r.upto(3) ? std::format("DROP MATERIALIZED VIEW {0} CASCADE; DROP VIEW {0}_c CASCADE", name) : std::format("REFRESH MATERIALIZED VIEW {}", name);
                }
                else if (what == 9 && !block) text = "";
                else if (what == 10 && points.empty()) {
                    text = rows(*db, "SELECT count(*) FROM pg_attribute WHERE attrelid = 'e'::regclass AND attname = 'pad'") == "1"
                               ? "ALTER TABLE e DROP COLUMN pad" : "ALTER TABLE e ADD COLUMN pad int DEFAULT 5";
                }
                else if (what == 11 && points.empty() && r.upto(3) == 0) {
                    // Its rows' RIDs were its keys, and are again.
                    text = rows(*db, "SELECT count(*) FROM pg_constraint WHERE conname = 'n_pkey'") == "1"
                               ? "ALTER TABLE n DROP CONSTRAINT n_pkey" : "DELETE FROM n WHERE id IN (SELECT id FROM n GROUP BY id HAVING count(*) > 1); ALTER TABLE n ADD CONSTRAINT n_pkey PRIMARY KEY (id)";
                }
                else {
                    text = change_values(r);
                    if (!points.empty() && text.starts_with("TRUNCATE")) text = "DELETE FROM " + text.substr(9);
                }
                done.push_back(text.empty() ? "-- opened again" : text);
                keep(std::format("{}_{}_now", name_of(kind), seed), {}, done);       // for a crash
                if (text.empty()) {
                    open();
                }
                else {
                    const auto ok = db->exec(text);
                    INFO(name_of(kind) << ", " << seed << "\n" << told());
                    if (!ok) {
                        INFO(to_string(ok.error()));
                        const std::string state(sqlstate(ok.error()));
                        if (state != "23505" && state != "23514") keep(std::format("{}_{}", name_of(kind), seed), {}, done);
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
                state.after(*db, text.empty() ? "SELECT" : text);
                std::erase_if(there, [&](const auto& v) { return rows(*db, std::format("SELECT count(*) FROM pg_class WHERE relname = '{}'", v.first)) == "0"; });
                for (const auto& [name, columns]: there) {
                    const std::string wrong = differs_as_text(*db, name, name + "_c");
                    if (!wrong.empty()) keep(std::format("{}_{}", name_of(kind), seed), {}, done);
                    REQUIRE(wrong == "");
                    compared++;
                    with_rows += rows(*db, std::format("SELECT count(*) FROM {}", name)) != "0";
                }
                if (!block && r.upto(8) == 0) {
                    on_a_copy(*db, file.path, kind, state, change_values(r), [&](Database& c) {
                        for (const auto& [name, columns]: there) REQUIRE(differs_as_text(c, name, name + "_c") == "");
                    });
                }
            }
            taken += state.taken;
            if (const char* dir = std::getenv("MEMORIA_TEST_KEEP")) std::filesystem::remove(std::filesystem::path(dir) / std::format("{}_{}_now.sql", name_of(kind), seed));
        }
    }
    CHECK(made > 10 * (to - from + 1));
    CHECK(compared > 250 * (to - from + 1));
    CHECK(with_rows > compared / 3);
    CHECK(taken > (to - from + 1) / 2);
}

// The circuit's state where it is large enough to have runs, and to be written anew: by statements of thousands of rows.
TEST_CASE("incremental views: the state of large views goes on", "[sql][incremental-views][law]")
{
    size_t anew = 0, taken = 0, most = 0;
    uint64_t from = 1, to = 1;
    if (const char* seeds = std::getenv("MEMORIA_TEST_SEEDS")) {
        std::sscanf(seeds, "%lu:%lu", &from, &to);
    }
    const std::map<std::string, std::string> views = {
        {"by_name", "SELECT n.name, count(*) AS c, sum(e.w) AS w, max(e.s) AS s FROM e JOIN n ON n.id = e.a GROUP BY n.name"},
        {"joined", "SELECT e.id, e.s, n.name FROM e LEFT JOIN n ON n.id = e.b"},
        {"bag", "SELECT a % 50 AS a, s FROM e WHERE w > 3"},
        {"pairs", "DATALOG $$ .table e(a not null, s or \"\") .table n(id, name or \"?\") .decl p(x: symbol, y: symbol) .output p p(cat(x, \"-\"), y) :- e(a, x), n(a, y). $$"},
    };
    for (const StoreKind kind: Kinds) {
        for (uint64_t seed = from; seed <= to; seed++) {
            Random r{std::mt19937_64(seed * 100 + 70 + uint64_t(kind))};
            TempFile file(name_of(kind));
            std::optional<Database> db;
            State state;
            const auto open = [&] {
                if (db) state.closing(*db);
                db.reset();
                auto o = Database::open(file.path, kind);
                REQUIRE(o);
                db.emplace(std::move(*o));
            };
            open();
            exec(*db, "CREATE TABLE e(id int PRIMARY KEY, a int, b int, w int, s text)");
            exec(*db, "CREATE TABLE n(id int PRIMARY KEY, name text)");
            exec(*db, "INSERT INTO n SELECT i, 'name ' || i % 700 FROM generate_series(1, 1000) i");
            for (const auto& [name, query]: views) {
                exec(*db, std::format("CREATE VIEW {0}_c AS {1}; CREATE MATERIALIZED VIEW {0} WITH (incremental = true) AS {1}", name, query));
            }
            int next = 1;
            std::string told;
            uint64_t journal = 0;
            const auto change = [&] {
                const int n = 200 + r.upto(4000), at = r.upto(next);
                switch (r.upto(8)) {
                    case 0: return std::format("DELETE FROM e WHERE id BETWEEN {} AND {}", at, at + n);
                    case 1: return std::format("UPDATE e SET a = a + 1, s = s || 'x' WHERE id BETWEEN {} AND {}", at, at + n);
                    case 2: return std::format("UPDATE e SET w = w + 2 WHERE id % 7 = {}", r.upto(7));
                    case 3: return std::format("UPDATE n SET name = name || '.' WHERE id % 40 = {}", r.upto(40));
                    case 4: return std::format("INSERT INTO e VALUES ({}, {}, NULL, 9, '{}')", next++, r.upto(1000), std::string(size_t(r.upto(60000)), 'z'));
                    default: {
                        const int first = std::exchange(next, next + n);
                        return std::format("INSERT INTO e SELECT i, i * {} % 1000, i * 7 % 1300, i % 11, 'text ' || i % {} FROM generate_series({}, {}) i",
                                           r.upto(100) + 1, r.upto(3000) + 1, first, first + n - 1);
                    }
                }
            };
            for (int i = 0; i < 40; i++) {
                std::string text = r.upto(6) == 0 ? "" : change();
                if (r.upto(12) == 0) {
                    text = rows(*db, "SELECT count(*) FROM pg_class WHERE relname = 'bag'") == "1"
                               ? "DROP MATERIALIZED VIEW bag" : std::format("CREATE MATERIALIZED VIEW bag WITH (incremental = true) AS {}", views.at("bag"));
                }
                told += (text.empty() ? "-- opened again" : text) + ";\n";
                INFO(name_of(kind) << ", " << seed << "\n" << told);
                if (text.empty()) {
                    open();
                    text = "SELECT";
                }
                else if (r.upto(5) == 0) {
                    exec(*db, "BEGIN; " + text + "; ROLLBACK");
                    exec(*db, text);
                }
                else {
                    exec(*db, text);
                }
                state.after(*db, text);
                const auto same = [&](Database& d) {
                    for (const auto& [name, query]: views) {
                        if (rows(d, std::format("SELECT count(*) FROM pg_class WHERE relname = '{}'", name)) == "1") REQUIRE(differs(d, name, name + "_c") == "");
                    }
                };
                same(*db);
                if (const std::string is = rows(*db, "SELECT journal FROM memoria_view_circuit"); !is.empty()) {
                    anew += std::stoull(is) < journal && State::of_rows(text);
                    journal = std::stoull(is);
                    most = std::max<size_t>(most, std::stoull(rows(*db, "SELECT stored FROM memoria_view_circuit")));
                }
                if (r.upto(8) == 0) on_a_copy(*db, file.path, kind, state, change(), same);
            }
            taken += state.taken;
        }
    }
    CHECK(taken > 3 * (to - from + 1));
    CHECK(anew > 3 * (to - from + 1));
    CHECK(most > 500000);
}

TEST_CASE("incremental views: what the store has of the circuit is of these rows, or is not used", "[sql][incremental-views]")
{
    for (const StoreKind kind: Kinds) {
        INFO(name_of(kind));
        TempFile file(name_of(kind));
        std::optional<Database> db;
        const auto open = [&] {
            db.reset();
            auto o = Database::open(file.path, kind);
            REQUIRE(o);
            db.emplace(std::move(*o));
        };
        const auto circuit = [&] { return rows(*db, "SELECT from_tables, from_state, unused FROM memoria_view_circuit"); };
        const auto same = [&] { return rows(*db, "SELECT count(*) FROM (TABLE v EXCEPT ALL TABLE v_c) d") + rows(*db, "SELECT count(*) FROM (TABLE v_c EXCEPT ALL TABLE v) d"); };
        open();
        exec(*db, "CREATE TABLE t(a int NOT NULL, s text); CREATE TABLE u(a int); INSERT INTO t SELECT i, 'text ' || i % 7 FROM generate_series(1, 100) i");
        exec(*db, "CREATE VIEW v_c AS SELECT s, count(*) AS n FROM t GROUP BY s; CREATE MATERIALIZED VIEW v WITH (incremental = true) AS TABLE v_c");
        CHECK(circuit() == "1,0,NULL");
        // The table's rows written again, while nothing computes the view: they may be others.
        open();
        CHECK(circuit() == "");
        exec(*db, "ALTER TABLE t ADD PRIMARY KEY (a)");
        CHECK(circuit() == "1,0,the table \"t\" has other rows");
        exec(*db, "INSERT INTO t VALUES (101, 'text 1')");
        CHECK(same() == "00");
        // What the write after has left is.
        open();
        exec(*db, "DELETE FROM t WHERE a < 20");
        CHECK(circuit() == "0,1,NULL");
        CHECK(same() == "00");
        // A table that no view reads does not matter; a REFRESH reads the tables.
        open();
        exec(*db, "INSERT INTO u VALUES (1)");
        CHECK(circuit() == "");
        exec(*db, "REFRESH MATERIALIZED VIEW v");
        CHECK(circuit() == "1,0,NULL");
        // Without a view the store keeps nothing; with one more, it has both.
        exec(*db, "CREATE MATERIALIZED VIEW w WITH (incremental = true) AS SELECT a FROM u");
        exec(*db, "INSERT INTO u VALUES (2)");
        open();
        exec(*db, "INSERT INTO u VALUES (3)");
        CHECK(circuit() == "0,1,NULL");
        CHECK(rows(*db, "SELECT count(*) FROM w") == "3");
        exec(*db, "DROP MATERIALIZED VIEW v");
        exec(*db, "INSERT INTO t VALUES (200, 'no view')");
        exec(*db, "INSERT INTO u VALUES (4)");
        open();
        exec(*db, "DELETE FROM u WHERE a = 1");
        CHECK(circuit() == "0,1,NULL");
        CHECK(rows(*db, "SELECT count(*) FROM w") == "3");
        exec(*db, "DROP MATERIALIZED VIEW w");
        CHECK(circuit() == "");
        open();
        exec(*db, "INSERT INTO u VALUES (5)");
        CHECK(circuit() == "");
    }
}

TEST_CASE("incremental views: a state of the circuit with bytes that are not its own is not used", "[sql][incremental-views]")
{
    // The keeper's container (ViewStateCtr, ctr_id in lib/storage), that SQL does not show.
    using Values = Multimap<BigInt, UTinyInt>;
    constexpr uint64_t n = (uint64_t(1) << 48) - 1;
    ApiProfileCtrID<CoreApiProfile> id(n, 0x5157, 0x5157, n);
    id.set_type(ApiProfileCtrID<CoreApiProfile>::Type::TYPE1);

    TempFile file(name_of(StoreKind::oltp));
    std::optional<Database> db;
    const auto open = [&] {
        db.reset();
        auto o = Database::open(file.path, StoreKind::oltp);
        REQUIRE(o);
        db.emplace(std::move(*o));
    };
    open();
    exec(*db, "CREATE TABLE t(a int PRIMARY KEY, s text); CREATE TABLE u(s text PRIMARY KEY, n int)");
    exec(*db, "INSERT INTO t SELECT i, 'text ' || i % 17 FROM generate_series(1, 400) i; INSERT INTO u SELECT 'text ' || i, i FROM generate_series(1, 12) i");
    exec(*db, "CREATE VIEW v_c AS SELECT t.s, u.n, count(*) AS c, sum(t.a) AS a FROM t LEFT JOIN u ON u.s = t.s GROUP BY t.s, u.n");
    exec(*db, "CREATE MATERIALIZED VIEW v WITH (incremental = true) AS TABLE v_c");

    std::mt19937_64 random(7);
    const auto dice = [&](size_t of) { return size_t(random() % of); };
    size_t refused = 0;
    for (int round = 0; round < 120; round++) {
        INFO("round " << round);
        // The store has the state of these rows, with a journal at times.
        for (size_t i = dice(4) + 1; i > 0; i--) exec(*db, std::format("INSERT INTO t VALUES ({}, 'text {}')", 1000 + round * 10 + int(i), dice(20)));
        REQUIRE(rows(*db, "SELECT stored + journal > 0 FROM memoria_view_circuit") == "t");
        db.reset();
        std::string what;
        {
            auto store = open_oltp_store(U8String(file.path), SWMRParams(32));
            const auto st = store->write([&](auto& txn) {
                txn.set_consistency_point(ConsistencyPoint::YES);
                const auto ctr = find<Values>(txn, id);
                std::vector<std::pair<int64_t, std::vector<uint8_t>>> all;
                for (auto cur = ctr::lower_bound(*ctr, std::numeric_limits<int64_t>::min()); cur; cur.advance()) {
                    std::vector<uint8_t> buf;
                    for (const auto& col: cur.run().spans()) {
                        const auto bytes = col.storage();
                        buf.insert(buf.end(), reinterpret_cast<const uint8_t*>(bytes.data()), reinterpret_cast<const uint8_t*>(bytes.data()) + bytes.size());
                    }
                    all.emplace_back(int64_t(cur.key()), std::move(buf));
                }
                REQUIRE(all.size() > 1);
                auto& [key, value] = all[dice(all.size())];
                what = std::format("value {} of {} bytes", key, value.size());
                switch (dice(5)) {
                    case 0: (void)ctr->remove_all(key, key + 1); what += " gone"; return;
                    case 1: value.resize(dice(value.size()) + 1); value.back() ^= 1; what += " cut"; break;
                    case 2: value = all[dice(all.size())].second; value.back() ^= uint8_t(1 + dice(255)); what += " another's"; break;
                    default: value[dice(value.size())] ^= uint8_t(1 + dice(255)); what += " with another byte"; break;
                }
                ctr->upsert(key, Span<const uint8_t>(value.data(), value.size()));
            });
            REQUIRE(st);
            store->close();
        }
        INFO(what);
        open();
        exec(*db, std::format("DELETE FROM t WHERE a = {}", 1 + round));
        const std::string is = rows(*db, "SELECT from_tables, from_state, unused FROM memoria_view_circuit");
        INFO(is);
        CHECK(is.starts_with("1,0,"));
        refused += is.contains("damaged");
        REQUIRE(rows(*db, "SELECT count(*) FROM (TABLE v EXCEPT ALL TABLE v_c) d") + rows(*db, "SELECT count(*) FROM (TABLE v_c EXCEPT ALL TABLE v) d") == "00");
        // What it wrote then is good.
        open();
        exec(*db, std::format("UPDATE u SET n = n + 1 WHERE s = 'text {}'", 1 + round % 12));
        CHECK(rows(*db, "SELECT from_tables, from_state, unused FROM memoria_view_circuit") == "0,1,NULL");
        REQUIRE(rows(*db, "SELECT count(*) FROM (TABLE v EXCEPT ALL TABLE v_c) d") + rows(*db, "SELECT count(*) FROM (TABLE v_c EXCEPT ALL TABLE v) d") == "00");
    }
    CHECK(refused > 80);
}

TEST_CASE("incremental views: texts of megabytes in the circuit's state", "[sql][incremental-views]")
{
    for (const StoreKind kind: Kinds) {
        INFO(name_of(kind));
        TempFile file(name_of(kind));
        std::optional<Database> db;
        const auto open = [&] {
            db.reset();
            auto o = Database::open(file.path, kind);
            REQUIRE(o);
            db.emplace(std::move(*o));
        };
        open();
        exec(*db, "CREATE TABLE t(a int PRIMARY KEY, s text)");
        exec(*db, "CREATE VIEW v_c AS SELECT s, count(*) AS n FROM t GROUP BY s; CREATE MATERIALIZED VIEW v WITH (incremental = true) AS TABLE v_c");
        const auto same = [&] { return rows(*db, "SELECT count(*) FROM (TABLE v EXCEPT ALL TABLE v_c) d") + rows(*db, "SELECT count(*) FROM (TABLE v_c EXCEPT ALL TABLE v) d"); };
        int a = 0;
        const auto insert = [&](size_t bytes, char c) { exec(*db, std::format("INSERT INTO t VALUES ({}, repeat('{}', {}))", ++a, c, bytes)); };
        insert(3'000'000, 'a');
        insert(10, 'b');
        open();
        insert(3'000'000, 'a');              // the text is there already
        CHECK(rows(*db, "SELECT from_tables, from_state, unused FROM memoria_view_circuit") == "0,1,NULL");
        CHECK(same() == "00");
        CHECK(rows(*db, "SELECT n, length(s) FROM v ORDER BY 1") == rows(*db, "SELECT n, length(s) FROM v_c ORDER BY 1"));
        insert(32 << 10, 'c');               // a value of the state's, a byte less, a byte more
        insert((32 << 10) - 1, 'd');
        insert((32 << 10) + 1, 'e');
        insert(5'000'000, 'f');
        exec(*db, "DELETE FROM t WHERE a = 1");
        open();
        exec(*db, "DELETE FROM t WHERE a = 3");      // nobody has the text now
        CHECK(rows(*db, "SELECT from_tables, from_state, unused FROM memoria_view_circuit") == "0,1,NULL");
        CHECK(same() == "00");
        open();
        insert(100, 'a');
        CHECK(rows(*db, "SELECT from_tables, from_state, unused FROM memoria_view_circuit") == "0,1,NULL");
        CHECK(same() == "00");
    }
}

TEST_CASE("incremental views: a table changed between a DROP and a CREATE of one transaction", "[sql][incremental-views]")
{
    for (const StoreKind kind: Kinds) {
        TempFile file(name_of(kind));
        auto o = Database::open(file.path, kind);
        REQUIRE(o);
        Database db = std::move(*o);
        const std::string of = "WITH (incremental = true) AS DATALOG $$ .table t(a, x or 0) .decl q(a: number, x: number) .output q q(a, x) :- t(a, x). $$";
        exec(db, "CREATE TABLE t(a int NOT NULL, x int); CREATE TABLE u(a int NOT NULL); INSERT INTO t VALUES (1, 1), (2, NULL)");
        exec(db, "CREATE MATERIALIZED VIEW other WITH (incremental = true) AS SELECT a FROM u");
        exec(db, "CREATE MATERIALIZED VIEW v " + of);
        for (const char* change: {"INSERT INTO t VALUES (3, 3)", "DELETE FROM t WHERE a = 1", "ALTER TABLE t DROP COLUMN x; ALTER TABLE t ADD COLUMN x int DEFAULT 7"}) {
            INFO(name_of(kind) << ": " << change);
            exec(db, "BEGIN");
            exec(db, "DROP MATERIALIZED VIEW v");
            exec(db, change);
            exec(db, "CREATE MATERIALIZED VIEW v " + of);
            CHECK(rows(db, "SELECT count(*) FROM (SELECT a, x FROM v EXCEPT SELECT a, coalesce(x, 0) FROM t) d") == "0");
            CHECK(rows(db, "SELECT count(*) FROM v") == rows(db, "SELECT count(*) FROM t"));
            exec(db, "INSERT INTO t VALUES (9, 9)");
            exec(db, "COMMIT");
            CHECK(rows(db, "SELECT count(*) FROM v WHERE a = 9 AND x = 9") == "1");
            exec(db, "DELETE FROM t WHERE a = 9");
            CHECK(rows(db, "SELECT count(*) FROM v") == rows(db, "SELECT count(*) FROM t"));
        }
    }
}

TEST_CASE("incremental views: an SQL query's rows, equal ones and NULLs too", "[sql][incremental-views]")
{
    for (const StoreKind kind: Kinds) {
        INFO(name_of(kind));
        TempFile file(name_of(kind));
        auto db = Database::open(file.path, kind);
        REQUIRE(db);
        exec(*db, "CREATE TABLE orders(id int PRIMARY KEY, who text, sum numeric(10, 2), at date)");
        exec(*db, "CREATE TABLE customers(name text, city varchar(20))");
        exec(*db, "INSERT INTO customers VALUES ('Ann', 'Riga'), ('Bob', NULL), ('ann', 'Oslo')");
        exec(*db, "INSERT INTO orders VALUES (1, 'ann', 12.50, '2026-01-31'), (2, 'bob', 5, NULL), (3, NULL, 100, '2026-02-01')");
        const std::string query = "SELECT o.who, c.city, o.sum * 2 AS twice, o.at + 1 AS next FROM orders o JOIN customers c ON lower(c.name) = o.who WHERE o.sum > 4";
        exec(*db, "CREATE VIEW big_c AS " + query);
        exec(*db, "CREATE MATERIALIZED VIEW big WITH (incremental = true) AS " + query);
        const auto big = [&] { return rows(*db, "SELECT * FROM big ORDER BY who, city"); };
        CHECK(big() == "ann,Oslo,25.00,2026-02-01 ann,Riga,25.00,2026-02-01 bob,NULL,10.00,NULL");
        exec(*db, "INSERT INTO customers VALUES ('BOB', NULL), ('BOB', NULL)");
        CHECK(big() == "ann,Oslo,25.00,2026-02-01 ann,Riga,25.00,2026-02-01 bob,NULL,10.00,NULL bob,NULL,10.00,NULL bob,NULL,10.00,NULL");
        // One of the equal rows goes, and comes back.
        exec(*db, "BEGIN");
        exec(*db, "SAVEPOINT s");
        exec(*db, "DELETE FROM customers WHERE name = 'Bob'");
        CHECK(rows(*db, "SELECT count(*) FROM big") == "4");
        exec(*db, "ROLLBACK TO s");
        CHECK(rows(*db, "SELECT count(*) FROM big") == "5");
        exec(*db, "UPDATE customers SET city = 'Bonn' WHERE name = 'Bob'");
        CHECK(rows(*db, "SELECT city, count(*) FROM big WHERE who = 'bob' GROUP BY city ORDER BY city") == "Bonn,1 NULL,2");
        exec(*db, "COMMIT");
        exec(*db, "UPDATE orders SET id = id + 10, sum = sum + 0.01");
        CHECK(differs_as_text(*db, "big", "big_c") == "");
        CHECK(rows(*db, "SELECT DISTINCT twice FROM big ORDER BY 1") == "10.02 25.02");
        exec(*db, "ALTER TABLE orders DROP CONSTRAINT orders_pkey");
        exec(*db, "INSERT INTO orders SELECT * FROM orders");
        CHECK(differs_as_text(*db, "big", "big_c") == "");
        exec(*db, "DELETE FROM orders WHERE who = 'ann'");
        CHECK(differs_as_text(*db, "big", "big_c") == "");
        CHECK(rows(*db, "SELECT count(*) FROM big") == "6");

        // A NULL is equal to nothing, a sum of a NULL is one, and the types are all there.
        exec(*db, "CREATE TABLE t(a int, b bigint, u uuid, j jsonb, r int4range, l text[], y bytea, c char(5), i interval, ts timestamptz)");
        const std::string all = "SELECT x.*, y.a + y.b AS s, x.a IS NULL AS n, x.j -> 'k' AS k FROM t x JOIN t y ON x.a = y.a OR x.a IS NULL";
        exec(*db, "CREATE VIEW all_c AS " + all);
        exec(*db, "CREATE MATERIALIZED VIEW every WITH (incremental = true) AS " + all);
        exec(*db, "INSERT INTO t VALUES (1, 2, '00000000-0000-0000-0000-000000000001', '{\"k\": [1, null]}', '[1,5)', '{a,NULL}', '\\x0001', 'x', '1 day', '2026-01-01 00:00Z'), "
                  "(1, NULL, NULL, 'null', 'empty', '{}', '', '', '-1 day 2 hours', 'infinity'), (NULL, 9223372036854775807, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL)");
        CHECK(differs_as_text(*db, "every", "all_c") == "");
        CHECK(rows(*db, "SELECT count(*), count(s), count(k) FROM every") == "7,3,2");
        exec(*db, "UPDATE t SET j = '{\"k\": null}', l = array_append(l, 'z') WHERE b IS NULL");
        CHECK(differs_as_text(*db, "every", "all_c") == "");
        exec(*db, "ALTER TABLE t DROP COLUMN y CASCADE");
        CHECK(rows(*db, "SELECT count(*) FROM pg_class WHERE relname = 'every'") == "0");
    }
}

TEST_CASE("incremental views: an SQL query's errors are the statement's", "[sql][incremental-views]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE e(a int, b int)");
    exec(*db, "INSERT INTO e VALUES (6, 2), (1, NULL)");
    exec(*db, "CREATE MATERIALIZED VIEW q WITH (incremental = true) AS SELECT a / b AS q FROM e");
    exec(*db, "CREATE MATERIALIZED VIEW safe WITH (incremental = true) AS SELECT a / b AS q FROM e WHERE b <> 0 AND 10 / b > 0");
    auto r = refused(*db, "INSERT INTO e VALUES (5, 5), (5, 0)");
    CHECK(r.state == "22012");
    CHECK(r.message == "division by zero");
    CHECK(sql_context(db->exec("INSERT INTO e VALUES (5, 0)").error()) == "one of the incremental materialized views \"q\", \"safe\"");
    CHECK(rows(*db, "SELECT count(*) FROM e") == "2");
    CHECK(rows(*db, "SELECT * FROM q ORDER BY 1") == "3 NULL");
    exec(*db, "CREATE MATERIALIZED VIEW other WITH (incremental = true) AS SELECT b FROM e WHERE 7 / b > 0");
    exec(*db, "DROP MATERIALIZED VIEW q");
    CHECK(sql_context(db->exec("INSERT INTO e VALUES (5, 0)").error()) == "incremental materialized view \"other\"");
    exec(*db, "DROP MATERIALIZED VIEW other");
    exec(*db, "INSERT INTO e VALUES (5, 5), (5, 0)");
    CHECK(rows(*db, "SELECT * FROM safe ORDER BY 1") == "1 3");
    // The same at CREATE: nothing is made.
    CHECK(refused(*db, "CREATE MATERIALIZED VIEW q WITH (incremental = true) AS SELECT a / b AS q FROM e").state == "22012");
    CHECK(rows(*db, "SELECT count(*) FROM pg_class WHERE relname = 'q'") == "0");
}

TEST_CASE("incremental views: what of SQL is refused", "[sql][incremental-views]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(a int NOT NULL, n text, at timestamptz, d date)");
    exec(*db, "CREATE TYPE mood AS ENUM ('sad', 'ok')");
    exec(*db, "CREATE TABLE m(a int, how mood)");
    exec(*db, "CREATE FUNCTION f(x int) RETURNS int IMMUTABLE LANGUAGE sql AS 'SELECT x + 1'");
    exec(*db, "CREATE VIEW top AS SELECT a FROM t ORDER BY a LIMIT 3");
    struct Case {
        const char *query, *says, *at;
    };
    for (const Case& c: std::vector<Case>{
             {"SELECT a FROM t ORDER BY a LIMIT 3", "LIMIT or OFFSET", "3"},
             {"SELECT a FROM t UNION ALL (SELECT a FROM t OFFSET 1)", "LIMIT or OFFSET", "1"},
             {"SELECT a, (SELECT max(b.a) FROM (SELECT a FROM t ORDER BY a LIMIT 3) b) FROM t", "LIMIT or OFFSET", "3"},
             {"SELECT DISTINCT ON (a) a, n FROM t ORDER BY a, n", "DISTINCT ON", "a) a, n"},
             {"SELECT a FROM t GROUP BY a HAVING random() < 0.5", "not of its arguments alone", "random() < 0"},
             {"SELECT string_agg(at::text, ',') FROM t", "not of its arguments alone", ""},
             {"SELECT a, row_number() OVER (ORDER BY a) FROM t", "window functions", "row_number()"},
             {"SELECT a, generate_series(1, a) FROM t", "return sets of rows", "generate_ser"},
             {"SELECT a, g FROM t, generate_series(1, 3) g", "return sets of rows", "generate_ser"},
             {"WITH RECURSIVE r AS (SELECT 1 AS x UNION ALL SELECT x + 1 FROM r WHERE x < 5) SELECT * FROM r", "WITH RECURSIVE", "r AS (SELECT"},
             {"SELECT relname FROM pg_class", "a relation of the system", "pg_class"},
             {"SELECT a, now() AS w FROM t", "not of its arguments alone", "now() AS w F"},
             {"SELECT a FROM t WHERE random() < 0.5", "not of its arguments alone", "random() < 0"},
             {"SELECT at::text FROM t", "not of its arguments alone", ""},
             {"SELECT at::date FROM t", "not of its arguments alone", ""},
             {"SELECT f(a) FROM t", "cannot call a user function yet: f()", "f(a) FROM t"},
             {"SELECT how::text FROM m", "the text of an enum's value", ""},
         }) {
        INFO(c.query);
        const auto r = refused(*db, std::string("CREATE MATERIALIZED VIEW v WITH (incremental = true) AS ") + c.query);
        CHECK(r.state == "0A000");
        CHECK(r.message.starts_with("an incremental materialized view cannot "));
        INFO(r.message);
        CHECK(r.message.find(c.says) != std::string::npos);
        INFO(r.at);
        CHECK((*c.at ? r.at.starts_with(c.at) : !r.at.empty()));
        CHECK(!r.hint.empty());
    }
    // Each subquery in an expression makes two or three cases.
    std::string many = "a = 0";
    for (int i = 0; i < 7; i++) many += std::format(" OR EXISTS (SELECT 1 FROM t x WHERE x.a = t.a + {})", i);
    CHECK(refused(*db, "CREATE MATERIALIZED VIEW v WITH (incremental = true) AS SELECT a FROM t WHERE " + many).message
          == "an incremental materialized view cannot have so many subqueries in one expression");
    // In a view that is read: there is no place for it in the statement.
    auto r = refused(*db, "CREATE MATERIALIZED VIEW v WITH (incremental = true) AS SELECT a FROM top");
    CHECK(r.message.find("LIMIT") != std::string::npos);
    CHECK(r.at == "");
    CHECK(r.detail == "It is in a view that the query reads.");
    CHECK(refused(*db, "CREATE MATERIALIZED VIEW v WITH (incremental = true) AS DATALOG $$.table top(a not null) .decl r(x: number) .output r r(x) :- top(x).$$").detail
          == "The view is \"top\".");
    // Nor may one that is read be made such.
    exec(*db, "CREATE VIEW some AS SELECT a FROM t");
    exec(*db, "CREATE MATERIALIZED VIEW v WITH (incremental = true) AS SELECT a FROM some");
    CHECK(refused(*db, "CREATE OR REPLACE VIEW some AS SELECT a FROM t LIMIT 2").state == "0A000");
    exec(*db, "INSERT INTO t VALUES (1)");
    exec(*db, "CREATE OR REPLACE VIEW some AS SELECT a + 1 AS a FROM t");
    CHECK(rows(*db, "SELECT * FROM v") == "2");
    exec(*db, "INSERT INTO t VALUES (2)");
    CHECK(rows(*db, "SELECT * FROM v ORDER BY 1") == "2 3");
}

namespace {

// The view, incremental and computed.
void both(Database& db, const std::string& name, const std::string& query)
{
    exec(db, std::format("CREATE VIEW {0}_c AS {1}; CREATE MATERIALIZED VIEW {0} WITH (incremental = true) AS {1}", name, query));
}

}   // namespace

TEST_CASE("incremental views: groups come, go and come again", "[sql][incremental-views]")
{
    for (const StoreKind kind: Kinds) {
        INFO(name_of(kind));
        TempFile file(name_of(kind));
        auto db = Database::open(file.path, kind);
        REQUIRE(db);
        exec(*db, "CREATE TABLE o(id int PRIMARY KEY, who text, sum numeric, f float8, n int, big bigint, i interval, at timestamptz, u uuid, c char(4))");
        exec(*db, "CREATE TABLE c(name text PRIMARY KEY, city text)");
        both(*db, "by_who", "SELECT who, count(*) AS n, sum(sum) AS s, avg(n) AS a, min(at) AS t, max(u::text) AS u, bool_and(n > 1) AS b, sum(big) AS big, sum(i) AS i, avg(i) AS ai, "
                            "min(sum) AS least, max(f) AS mf, sum(f) AS sf "
                            "FROM o GROUP BY who HAVING count(*) > 0");
        both(*db, "whole", "SELECT count(*) AS n, count(DISTINCT who) AS people, sum(n) AS s, avg(f) AS f, array_agg(n ORDER BY id) AS l FROM o");
        both(*db, "keys", "SELECT DISTINCT round(sum, 1) AS r, c FROM o");
        both(*db, "customers", "SELECT c.name, o.id, o.sum FROM c LEFT JOIN o ON o.who = c.name AND o.n > 0");
        both(*db, "full_of", "SELECT c.name, o.id FROM c FULL JOIN o ON o.who = c.name");
        both(*db, "idle", "SELECT name FROM c WHERE NOT EXISTS (SELECT 1 FROM o WHERE o.who = c.name)");
        both(*db, "each", "SELECT name, (SELECT count(*) FROM o WHERE o.who = c.name) AS n, (SELECT sum(sum) FROM o WHERE who = name) AS s, "
                          "ARRAY(SELECT id FROM o WHERE who = name ORDER BY id DESC) AS ids FROM c");
        both(*db, "no_one", "SELECT name FROM c WHERE name NOT IN (SELECT who FROM o)");
        both(*db, "some_or", "SELECT id FROM o WHERE n > 5 OR EXISTS (SELECT 1 FROM c WHERE name = who) OR id = (SELECT max(id) FROM o)");
        const std::vector<std::string> all{"by_who", "whole", "keys", "customers", "full_of", "idle", "each", "no_one", "some_or"};
        const auto check = [&](const std::string& after) {
            INFO(after);
            for (const auto& v: all) CHECK(differs_as_text(*db, v, v + "_c") == "");
        };
        check("nothing");
        CHECK(rows(*db, "SELECT * FROM whole") == "0,0,NULL,NULL,NULL");
        for (const std::string text: {
                 "INSERT INTO c VALUES ('ann', 'Riga'), ('bob', NULL), ('cid', 'Oslo')",
                 "INSERT INTO o VALUES (1, 'ann', 1.50, 0.25, 1, 9223372036854775807, '1 day', '2026-01-01', '00000000-0000-0000-0000-000000000001', 'a'), "
                 "(2, 'ann', 2.250, 1e150, 2, 1, '-2 hours', 'infinity', NULL, 'a  '), (3, 'bob', NULL, 'NaN', 0, NULL, NULL, NULL, NULL, NULL)",
                 "UPDATE o SET f = -2 WHERE id = 3",
                 "INSERT INTO o VALUES (4, NULL, 12345678901234567890123456789012345678901234567890.123, 'infinity', 7, -5, '1 month', '-infinity', "
                 "'ffffffff-0000-0000-0000-000000000001', 'b')",
                 "INSERT INTO o SELECT id + 10, who, -sum, f, -n, big / 4, -i, at, u, c FROM o WHERE id <> 1",
                 "INSERT INTO o VALUES (20, 'ann', 'NaN', '-infinity', 3, 0, NULL, NULL, NULL, 'a')",
                 "DELETE FROM o WHERE id IN (4, 20)",
                 "DELETE FROM o WHERE who = 'ann'",
                 "BEGIN; DELETE FROM o; ROLLBACK",
                 "DELETE FROM c WHERE name = 'cid'",
                 "DELETE FROM o",
                 "INSERT INTO o(id, who, n) VALUES (1, 'cid', 1), (2, 'ann', NULL)",
             }) {
            const auto ok = db->exec(text);
            INFO(text << (ok ? "" : ": " + to_string(ok.error())));
            CHECK(ok);
            check(text);
        }
        CHECK(rows(*db, "SELECT name, n, s, ids FROM each ORDER BY 1") == "ann,1,NULL,{2} bob,0,NULL,{}");
        // An aggregate's error is the statement's, and so is a second row.
        const std::string state(sqlstate(db->exec("INSERT INTO o(id, who, i) VALUES (30, 'x', '100000000 years'), (31, 'x', '100000000 years')").error()));
        CHECK(state == "22008");
        check("an error");
        both(*db, "city_of", "SELECT id, (SELECT city FROM c WHERE c.name = o.who) AS city FROM o");
        exec(*db, "ALTER TABLE c DROP CONSTRAINT c_pkey");
        auto r = refused(*db, "INSERT INTO c VALUES ('ann', 'Bonn')");
        CHECK(r.state == "21000");
        CHECK(r.message == "more than one row returned by a subquery used as an expression");
        exec(*db, "UPDATE c SET city = 'Bonn' WHERE name = 'ann'");
        CHECK(differs_as_text(*db, "city_of", "city_of_c") == "");
        check("the end");
    }
}
