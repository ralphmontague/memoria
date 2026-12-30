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

// now() in incremental views (docs/sql-views-time-design.md). The laws:
//  - W6: after any statement and any tick a view has the rows of its query with the view's time for now();
//  - T1: ticks at some times leave what one tick at the last of them does;
//  - T2: the time goes back only with a ROLLBACK, or by REFRESH;
//  - T3: a tick with nothing due takes no writer;
//  - what is refused says its code, its place and the way round.

#include <memoria/sql/database.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/value.hpp>
#include <memoria/memoria.hpp>

#include <catch2/catch_test_macros.hpp>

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

struct TempFile {
    std::string path;
    explicit TempFile(std::string_view tag):
        path((std::filesystem::temp_directory_path() / std::format("memoria_views_time_{}_{}.db", tag, ::getpid())).string())
    {
        std::filesystem::remove(path);
    }
    ~TempFile() { std::filesystem::remove(path); }
};

constexpr StoreKind Kinds[] = {StoreKind::memory, StoreKind::oltp, StoreKind::swmr};
const char* name_of(StoreKind k) { return k == StoreKind::memory ? "memory" : k == StoreKind::oltp ? "oltp" : "swmr"; }

constexpr int64_t Second = 1'000'000;
// 2100-01-01: the machine's clock does not come to it while a test runs.
constexpr int64_t T0 = int64_t(36525) * 86400 * Second;

std::string literal(int64_t t)
{
    return std::format("(timestamptz '2000-01-01 00:00:00+00' + interval '{} days' + interval '{} microseconds')", t / (86400 * Second), t % (86400 * Second));
}
std::string at(int64_t seconds) { return literal(T0 + seconds * Second); }

int64_t tick(Database& db, int64_t t)
{
    auto r = db.tick(t);
    if (!r) {
        FAIL("tick: " + to_string(r.error()));
    }
    return r->value_or(-1);
}

std::string replaced(std::string text, const std::string& what, const std::string& by)
{
    for (size_t i = 0; (i = text.find(what, i)) != std::string::npos; i += by.size()) text.replace(i, what.size(), by);
    return text;
}

// The clock that statements see, while it lives.
struct Clock {
    static inline int64_t now{};
    explicit Clock(int64_t t)
    {
        now = t;
        Database::set_view_clock([] { return now; });
    }
    ~Clock() { Database::set_view_clock(nullptr); }
    Clock(const Clock&) = delete;
};

struct Random {
    std::mt19937_64 gen;
    int upto(int n) { return int(gen() % uint64_t(n)); }
    template <typename T>
    const T& of(const std::vector<T>& xs) { return xs[size_t(upto(int(xs.size())))]; }
};

// A condition with the time over the columns of `a`.
std::string condition(Random& r, const std::string& a)
{
    const auto time = [&] { return a + (r.upto(3) ? ".at" : ".till"); };
    const auto secs = [&] { return std::format("interval '{} seconds'", r.upto(30)); };
    const char* const ops[] = {"<", "<=", ">", ">="};
    const std::string op = ops[r.upto(4)];
    switch (r.upto(10)) {
        case 0: return std::format("{} {} now()", time(), op);
        case 1: return std::format("now() {} {}", op, time());
        case 2: return std::format("{} {} now() - {}", time(), op, secs());
        case 3: return std::format("{} + {} {} now()", time(), secs(), op);
        case 4: return std::format("now() - {} {} {}", time(), op, secs());
        case 5: return std::format("{} > {} - now()", secs(), time());
        case 6: return std::format("{} BETWEEN now() - {} AND now() + {}", time(), secs(), secs());
        case 7: return std::format("date_bin('10 seconds', {}, '2000-01-01 00:00Z') {} now() - {}", time(), op, secs());
        case 8: return std::format("coalesce({0}.at, {0}.till) {1} now()", a, op);
        default: return std::format("{0}.at <= now() AND {0}.till > current_timestamp", a);
    }
}

// Two columns: id int, n bigint. `over`: a view there is, or "ev".
std::string query(Random& r, const std::string& over)
{
    const auto c = [&](const char* a) { return condition(r, a); };
    const std::string from = over == "ev" ? "(SELECT id, v::bigint AS n FROM ev)" : over;
    const std::string maybe = r.upto(2) ? " WHERE " + c("a") : "";
    switch (r.upto(18)) {
        case 0: return "SELECT a.id, a.v::bigint AS n FROM ev a WHERE " + c("a");
        case 1: return "SELECT a.k AS id, count(*) AS n FROM ev a WHERE " + c("a") + " GROUP BY a.k";
        case 2: return "SELECT a.k AS id, sum(a.v) AS n FROM ev a WHERE a.v > 2 AND " + c("a") + " GROUP BY a.k";
        case 3: return "SELECT a.id, b.id::bigint AS n FROM ev a JOIN ev b ON a.k = b.k AND " + c("b") + maybe;
        case 4: return "SELECT a.id, b.id::bigint AS n FROM ev a LEFT JOIN ev b ON a.k = b.k AND " + c("b") + maybe;
        case 5: return "SELECT a.id, b.id::bigint AS n FROM (SELECT * FROM ev a WHERE " + c("a") + ") a FULL JOIN (SELECT * FROM ev b WHERE " + c("b") + ") b ON a.k = b.k";
        case 6: return std::format("SELECT a.id, a.k::bigint AS n FROM ev a WHERE {}EXISTS (SELECT 1 FROM ev b WHERE b.k = a.k AND b.id <> a.id AND {})", r.upto(2) ? "NOT " : "", c("b"));
        case 7: return std::format("SELECT a.id, a.k::bigint AS n FROM ev a WHERE {}EXISTS (SELECT 1 FROM d WHERE d.k = a.k AND {})", r.upto(2) ? "NOT " : "", c("a"));
        case 8: return std::format("SELECT a.k AS id, count(*) AS n FROM ev a GROUP BY a.k HAVING max(a.at) {} now() - interval '{} seconds'", r.upto(2) ? "<" : ">=", r.upto(20));
        case 9: return "SELECT DISTINCT a.k AS id, 1::bigint AS n FROM ev a WHERE " + c("a");
        case 10: {
            const char* const ops[] = {"UNION ALL", "UNION", "EXCEPT", "INTERSECT"};
            return "SELECT a.k AS id, a.v::bigint AS n FROM ev a WHERE " + c("a") + " " + ops[r.upto(4)] + " SELECT b.k, b.v FROM ev b WHERE " + c("b");
        }
        case 11: return "SELECT a.id, (SELECT count(*) FROM ev b WHERE b.k = a.k AND " + c("b") + ") AS n FROM ev a" + maybe;
        case 12: return std::format("SELECT a.id, a.v::bigint AS n FROM ev a WHERE a.k {}IN (SELECT b.v FROM ev b WHERE {})", r.upto(2) ? "NOT " : "", c("b"));
        case 13: return std::format("SELECT a.id, a.v::bigint AS n FROM ev a WHERE (SELECT max(b.at) FROM ev b WHERE b.k = a.k) > now() - interval '{} seconds'", r.upto(20));
        case 14: return "SELECT a.id, l.n FROM ev a, LATERAL (SELECT count(*) AS n FROM ev b WHERE b.k = a.k AND " + c("b") + " AND " + c("a") + ") l";
        case 15: return "SELECT a.id, x.k::bigint AS n FROM ev a JOIN d x ON x.k = a.k AND a.at + interval '5 seconds' > now() AND x.since <= now()";
        case 16: return std::format("SELECT a.id, q.n FROM {} q JOIN ev a ON a.k = q.id AND {}", from, c("a"));
        default: return std::format("SELECT q.id, count(*) AS n FROM {} q LEFT JOIN ev a ON a.id = q.id AND {} GROUP BY q.id", from, c("a"));
    }
}

std::string time_of(Random& r)
{
    const int what = r.upto(20);
    return what == 0 ? "NULL" : what == 1 ? "'infinity'" : what == 2 ? "'-infinity'" : at(r.upto(120) - 20);
}

std::string change(Random& r)
{
    switch (r.upto(8)) {
        case 0: case 1: case 2: {
            std::string t = "INSERT INTO ev VALUES ";
            for (int i = r.upto(4); i >= 0; i--) t += std::format("({}, {}, {}, {}, {}){}", r.upto(20), r.upto(5), time_of(r), time_of(r), r.upto(6), i ? ", " : "");
            return t;
        }
        case 3: return std::format("UPDATE ev SET at = {} WHERE id = {}", time_of(r), r.upto(20));
        case 4: return std::format("UPDATE ev SET till = at + interval '{} seconds', v = v + 1 WHERE k = {}", r.upto(40), r.upto(5));
        case 5: return std::format("DELETE FROM ev WHERE id = {}", r.upto(20));
        case 6: return std::format("INSERT INTO d VALUES ({}, {})", r.upto(5), time_of(r));
        default: return std::format("DELETE FROM d WHERE k = {}", r.upto(5));
    }
}

// The rows that the view has too many, and those it has not, of its query at the time.
std::string differs(Database& db, const std::string& view, const std::string& query, int64_t time)
{
    const std::string is = replaced(replaced(query, "now()", literal(time)), "current_timestamp", literal(time));
    const std::string r = rows(db, std::format("SELECT (SELECT count(*) FROM (TABLE {0} EXCEPT ALL ({1})) x), (SELECT count(*) FROM (({1}) EXCEPT ALL TABLE {0}) x)", view, is));
    return r == "0,0" ? std::string() : std::format("{}: {} (rows too many, rows missing) at {}", view, r, (time - T0) / double(Second));
}

std::optional<int64_t> micros(const std::string& s) { return s.empty() || s == "NULL" ? std::nullopt : std::optional<int64_t>(std::stoll(s)); }
constexpr const char* Epoch = "'2000-01-01 00:00Z'::timestamptz";
std::optional<int64_t> view_time(Database& db, const char* column)
{
    return micros(rows(db, std::format("SELECT (extract(epoch from {} - {}) * 1000000)::bigint FROM memoria_view_circuit", column, Epoch)));
}

void make_tables(Database& db)
{
    exec(db, "CREATE TABLE ev(id int, k int, at timestamptz, till timestamptz, v int); CREATE TABLE d(k int, since timestamptz)");
}

}

TEST_CASE("views by the time: rows go and come by themselves", "[sql][views-time]")
{
    for (const StoreKind kind: Kinds) {
        INFO(name_of(kind));
        TempFile file(name_of(kind));
        auto db = Database::open(file.path, kind);
        REQUIRE(db);
        make_tables(*db);
        exec(*db, "CREATE MATERIALIZED VIEW last WITH (incremental = true) AS SELECT k, count(*) AS n FROM ev WHERE at > now() - interval '10 seconds' GROUP BY k");
        exec(*db, "CREATE MATERIALIZED VIEW over WITH (incremental = true) AS SELECT id FROM ev WHERE till <= now()");
        CHECK(tick(*db, T0) == -1);
        exec(*db, std::format("INSERT INTO ev VALUES (1, 1, {}, {}), (2, 1, {}, {}), (3, 2, {}, NULL)", at(0), at(5), at(3), at(30), at(-20)));
        CHECK(rows(*db, "SELECT * FROM last ORDER BY 1") == "1,2 2,1");       // nothing was due: the time is the statement's
        CHECK(rows(*db, "SELECT * FROM over ORDER BY 1") == "");
        CHECK(tick(*db, T0 + 4 * Second) == T0 + 5 * Second);
        CHECK(rows(*db, "SELECT * FROM last ORDER BY 1") == "1,2");
        CHECK(rows(*db, "SELECT * FROM over ORDER BY 1") == "");
        CHECK(tick(*db, T0 + 5 * Second) == T0 + 10 * Second);
        CHECK(rows(*db, "SELECT * FROM over ORDER BY 1") == "1");
        CHECK(tick(*db, T0 + 10 * Second - 1) == T0 + 10 * Second);
        CHECK(rows(*db, "SELECT * FROM last ORDER BY 1") == "1,2");
        CHECK(tick(*db, T0 + 10 * Second) == T0 + 13 * Second);
        CHECK(rows(*db, "SELECT * FROM last ORDER BY 1") == "1,1");
        // A statement's step has what is due by then, and the time does not go back.
        exec(*db, std::format("INSERT INTO ev VALUES (4, 7, {}, {})", at(0), at(10)));
        CHECK(rows(*db, "SELECT * FROM last ORDER BY 1") == "1,1");
        CHECK(rows(*db, "SELECT * FROM over ORDER BY 1") == "1 4");
        CHECK(tick(*db, T0 + 100 * Second) == -1);
        CHECK(rows(*db, "SELECT * FROM last") == "");
        CHECK(rows(*db, "SELECT * FROM over ORDER BY 1") == "1 2 4");
        CHECK(view_time(*db, "time") == T0 + 100 * Second);
        CHECK(tick(*db, T0) == -1);
        CHECK(view_time(*db, "time") == T0 + 100 * Second);
        CHECK(rows(*db, "SELECT next_due, error FROM memoria_view_circuit") == "NULL,NULL");
        // REFRESH takes the machine's.
        exec(*db, "REFRESH MATERIALIZED VIEW last");
        CHECK(view_time(*db, "time").value() < T0);
        CHECK(rows(*db, "SELECT * FROM last ORDER BY 1") == "1,2 2,1 7,1");
        CHECK(rows(*db, "SELECT * FROM over") == "");
        // Not in a transaction.
        exec(*db, "BEGIN");
        const auto r = db->tick();
        REQUIRE(!r);
        CHECK(sqlstate(r.error()) == "25001");
        exec(*db, "ROLLBACK");
    }
}

TEST_CASE("views by the time: a tick with nothing due waits for nobody", "[sql][views-time]")
{
    for (const StoreKind kind: Kinds) {
        INFO(name_of(kind));
        TempFile file(name_of(kind));
        auto db = Database::open(file.path, kind);
        REQUIRE(db);
        make_tables(*db);
        CHECK(tick(*db, T0) == -1);
        exec(*db, "CREATE MATERIALIZED VIEW plain WITH (incremental = true) AS SELECT id FROM ev");
        CHECK(tick(*db, T0) == -1);
        CHECK(rows(*db, "SELECT time, next_due FROM memoria_view_circuit") == "NULL,NULL");
        exec(*db, "CREATE MATERIALIZED VIEW last WITH (incremental = true) AS SELECT id FROM ev WHERE at > now()");
        exec(*db, std::format("INSERT INTO ev VALUES (1, 1, {}, NULL, 1)", at(5)));
        auto other = db->session();
        exec(other, "BEGIN");
        exec(other, "INSERT INTO d VALUES (1, NULL)");
        CHECK(tick(*db, T0) == T0 + 5 * Second);
        // The writer is this thread's: what would wait for it is told so.
        const auto due = db->tick(T0 + 5 * Second);
        REQUIRE(!due);
        CHECK(sqlstate(due.error()) == "40P01");
        exec(other, "COMMIT");
        CHECK(tick(*db, T0 + 5 * Second) == -1);
        CHECK(rows(*db, "SELECT * FROM last") == "");
    }
}

TEST_CASE("views by the time: after an open the clock goes on from the store", "[sql][views-time]")
{
    for (const StoreKind kind: {StoreKind::oltp, StoreKind::swmr}) {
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
        make_tables(*db);
        exec(*db, "CREATE MATERIALIZED VIEW last WITH (incremental = true) AS SELECT id FROM ev WHERE at > now()");
        exec(*db, std::format("INSERT INTO ev VALUES (1, 1, {}, NULL, 1), (2, 1, {}, NULL, 1)", at(5), at(9)));
        CHECK(tick(*db, T0 + 6 * Second) == T0 + 9 * Second);
        open();
        CHECK(rows(*db, "SELECT * FROM last") == "2");
        CHECK(tick(*db, T0 + 7 * Second) == T0 + 9 * Second);
        CHECK(rows(*db, "SELECT from_tables, from_state, unused FROM memoria_view_circuit") == "0,1,NULL");
        CHECK(view_time(*db, "time") == T0 + 6 * Second);
        open();
        CHECK(tick(*db, T0 + 9 * Second) == -1);
        CHECK(rows(*db, "SELECT from_tables, from_state FROM memoria_view_circuit") == "0,1");
        CHECK(rows(*db, "SELECT * FROM last") == "");
        open();
        exec(*db, "BEGIN");
        exec(*db, std::format("INSERT INTO ev VALUES (3, 1, {}, NULL, 1)", at(20)));
        CHECK(rows(*db, "SELECT * FROM last") == "3");
        exec(*db, "ROLLBACK");
        CHECK(view_time(*db, "time") == T0 + 9 * Second);
        CHECK(rows(*db, "SELECT * FROM last") == "");
    }
}

TEST_CASE("views by the time: an error of a row that comes due", "[sql][views-time]")
{
    auto db = Database::open();
    REQUIRE(db);
    make_tables(*db);
    exec(*db, "CREATE MATERIALIZED VIEW q WITH (incremental = true) AS SELECT id, 10 / v AS n FROM ev WHERE at <= now()");
    CHECK(tick(*db, T0) == -1);
    exec(*db, std::format("INSERT INTO ev VALUES (1, 1, {}, NULL, 1), (2, 1, {}, NULL, 0), (3, 1, {}, NULL, 2)", at(-1), at(5), at(5)));
    CHECK(tick(*db, T0) == T0 + 5 * Second);
    CHECK(rows(*db, "SELECT * FROM q ORDER BY 1") == "1,10");
    for (int i = 0; i < 2; i++) {
        const auto r = db->tick(T0 + 5 * Second);
        REQUIRE(!r);
        CHECK(sqlstate(r.error()) == "22012");
        CHECK(rows(*db, "SELECT * FROM q ORDER BY 1") == "1,10");
        CHECK(rows(*db, "SELECT error FROM memoria_view_circuit") == "division by zero");
    }
    exec(*db, "UPDATE ev SET v = 5 WHERE id = 2");
    CHECK(tick(*db, T0 + 5 * Second) == -1);
    CHECK(rows(*db, "SELECT * FROM q ORDER BY 1") == "1,10 2,2 3,5");
    CHECK(rows(*db, "SELECT error FROM memoria_view_circuit") == "NULL");
}

TEST_CASE("views by the time: what is refused, and how it is said", "[sql][views-time]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(a int, at timestamptz, ts timestamp, d date, lasts interval)");
    struct Case {
        const char *query, *says, *at, *hint;
    };
    for (const Case& c: std::vector<Case>{
             {"SELECT a, now() - at AS ago FROM t", "cannot have now() but in a condition", "now() - at", "WHERE at > now()"},
             {"SELECT a FROM t WHERE at > now() OR a = 1", "cannot have now() but in a condition", "now() OR a", "WHERE at > now()"},
             {"SELECT a FROM t WHERE NOT (at > now())", "cannot have now() but in a condition", "now())", "WHERE at > now()"},
             {"SELECT a FROM t WHERE at = now()", "cannot have now() but in a condition", "now()", "WHERE at > now()"},
             {"SELECT a FROM t WHERE date_trunc('day', now()) < at", "cannot have now() but in a condition", "now()) < at", "WHERE at > now()"},
             {"SELECT a FROM t WHERE d = current_date", "cannot have now() but in a condition", "current_date", "WHERE at > now()"},
             {"SELECT a FROM t WHERE ts > localtimestamp", "cannot have now() but in a condition", "localtimesta", "WHERE at > now()"},
             {"SELECT a FROM t WHERE at > statement_timestamp()", "cannot have now() but in a condition", "statement_ti", "WHERE at > now()"},
             {"SELECT a FROM t WHERE ts > now()", "without time zone", "", "AT TIME ZONE 'UTC'"},
             {"SELECT a FROM t WHERE d > now() - interval '3 days'", "without time zone", "", "AT TIME ZONE 'UTC'"},
             {"SELECT a FROM t WHERE at > now() - interval '1 month'", "cannot add months to now()", "", "interval '30 days'"},
             {"SELECT a FROM t WHERE at > now() - lasts", "not the same for all rows", "", "WHERE at + lasts > now()"},
             {"SELECT max(at) FILTER (WHERE at > now()) FROM t", "cannot have now() but in a condition", "now())", "WHERE at > now()"},
         }) {
        INFO(c.query);
        const auto text = std::string("CREATE MATERIALIZED VIEW v WITH (incremental = true) AS ") + c.query;
        const auto r = db->exec(text);
        REQUIRE(!r);
        INFO(to_string(r.error()) << "\n" << sql_hint(r.error()));
        CHECK(sqlstate(r.error()) == "0A000");
        CHECK(sql_message(r.error()).find(c.says) != std::string::npos);
        CHECK(sql_hint(r.error()).find(c.hint) != std::string::npos);
        const int pos = sql_position(r.error());
        CHECK(pos);
        if (pos && *c.at) CHECK(text.substr(size_t(pos - 1)).starts_with(c.at));
    }
    // And what is not.
    for (const char* q: {"SELECT a FROM t WHERE at > now() - interval '7 days'", "SELECT a FROM t WHERE ts AT TIME ZONE 'UTC' > now()",
                         "SELECT a FROM t WHERE at > now() - 3 * interval '1 hour'", "SELECT a FROM t WHERE at + interval '1 day' > now() AND a > 1",
                         "SELECT a, at + interval '10 minutes' AS till FROM t", "SELECT a FROM t WHERE timestamptz '2100-01-01 00:00Z' <= now()",
                         "SELECT a FROM t WHERE at > transaction_timestamp()"}) {
        INFO(q);
        exec(*db, std::format("CREATE MATERIALIZED VIEW v WITH (incremental = true) AS {}", q));
        exec(*db, "INSERT INTO t VALUES (2, '2100-01-01', '2100-01-01', '2100-01-01', NULL)");
        tick(*db, T0 - 1);
        exec(*db, "DROP MATERIALIZED VIEW v; DELETE FROM t");
    }
}

TEST_CASE("views by the time: under Datalog, partitions and other views", "[sql][views-time]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE p(k int NOT NULL, at timestamptz) PARTITION BY RANGE (k);"
              "CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (0) TO (10); CREATE TABLE p2(at timestamptz, k int NOT NULL);"
              "ALTER TABLE p ATTACH PARTITION p2 FOR VALUES FROM (10) TO (20)");
    exec(*db, "CREATE VIEW fresh AS SELECT k FROM p WHERE at > now()");
    exec(*db, "CREATE MATERIALIZED VIEW dl WITH (incremental = true) AS DATALOG $$ .table fresh(k not null) .decl twice(n: number) .output twice twice(k * 2) :- fresh(k). $$");
    exec(*db, "CREATE MATERIALIZED VIEW n WITH (incremental = true) AS SELECT count(*) AS n FROM dl");
    tick(*db, T0);
    exec(*db, std::format("INSERT INTO p VALUES (1, {}), (12, {}), (13, 'infinity')", at(3), at(5)));
    CHECK(rows(*db, "SELECT * FROM dl ORDER BY 1") == "2 24 26");
    CHECK(tick(*db, T0 + 3 * Second) == T0 + 5 * Second);
    CHECK(rows(*db, "SELECT * FROM dl ORDER BY 1") == "24 26");
    CHECK(rows(*db, "SELECT * FROM n") == "2");
    exec(*db, "ALTER TABLE p DETACH PARTITION p2");
    CHECK(rows(*db, "SELECT * FROM n") == "0");
    CHECK(tick(*db, T0 + 9 * Second) == -1);
    exec(*db, "ALTER TABLE p ATTACH PARTITION p2 FOR VALUES FROM (10) TO (20)");
    CHECK(rows(*db, "SELECT * FROM dl ORDER BY 1") == "24 26");       // nothing was due at that tick: the time stood
    CHECK(tick(*db, T0 + 9 * Second) == -1);
    CHECK(rows(*db, "SELECT * FROM dl ORDER BY 1") == "26");
}

TEST_CASE("views by the time: random queries, changes and times", "[sql][views-time][law]")
{
    uint64_t from = 1, to = 10;
    if (const char* seeds = std::getenv("MEMORIA_TEST_SEEDS")) {
        std::sscanf(seeds, "%lu:%lu", &from, &to);
    }
    size_t compared = 0, with_rows = 0, moved = 0, taken = 0;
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
            make_tables(*db);
            std::map<std::string, std::string> there;            // their queries, over the tables
            std::vector<int64_t> times;                          // at BEGIN, and at the savepoints
            std::string done;
            const Clock clock(T0);
            int64_t& now = Clock::now;
            int64_t time = T0;
            std::optional<int64_t> last;                         // of the last commit, if the store knows it
            int points = 0, next = 0;
            bool block = false;
            tick(*db, now);
            for (int i = 0; i < 70; i++) {
                std::string text;
                const int what = r.upto(20);
                std::optional<int64_t> due;
                // A statement's step has the time that it comes at, in a block too; the clock may be put back a little.
                if (r.upto(3) == 0) {
                    now += r.upto(5) ? r.upto(4) * Second : -r.upto(2) * Second;
                    done += std::format("-- {}\n", (now - T0) / double(Second));
                }
                if (what == 0 && !block) text = "BEGIN";
                else if (what == 1 && block) text = "COMMIT";
                else if (what == 2 && block) text = "ROLLBACK";
                else if (what == 3 && block) text = std::format("SAVEPOINT s{}", points);
                else if (what == 4 && points) text = std::format("ROLLBACK TO s{}", r.upto(points));
                else if ((what == 5 || i < 3) && !block && there.size() < 5) {
                    std::string over = "ev", its;
                    if (!there.empty() && r.upto(2)) over = std::next(there.begin(), r.upto(int(there.size())))->first;
                    its = query(r, over);
                    const std::string name = std::format("q{}", next++);
                    text = std::format("CREATE MATERIALIZED VIEW {} WITH (incremental = true) AS {}", name, its);
                    there[name] = over == "ev" ? its : replaced(its, "FROM " + over + " q", "FROM (" + there[over] + ") q");
                }
                else if (what == 6 && !block && !there.empty()) {
                    const auto& name = std::next(there.begin(), r.upto(int(there.size())))->first;
                    text = std::format("{} MATERIALIZED VIEW {}{}", r.upto(3) ? "DROP" : "REFRESH", name, "");
                    if (text.starts_with("DROP")) text += " CASCADE";
                }
                else if (what == 7 && !block) text = "-- opened again";
                else if (what >= 8 && what <= 12 && !block) {
                    now += r.upto(3) ? r.upto(5) * Second : r.upto(3) - 1;
                    text = "-- tick";
                }
                else text = change(r);
                done += text + (text == "-- tick" ? std::format(" {}", (now - T0) / double(Second)) : "") + ";\n";
                INFO(name_of(kind) << ", " << seed << "\n" << done);
                if (text == "-- opened again") {
                    open();
                    if (kind == StoreKind::memory) last.reset();
                }
                else if (text == "-- tick") {
                    due = tick(*db, now);
                    moved++;
                }
                else exec(*db, text);
                if (text == "BEGIN") {
                    block = true;
                    times = {time};
                }
                else if (text == "COMMIT" || text == "ROLLBACK") {
                    // What had been computed may be thrown away with it: then no time is told.
                    if (text == "ROLLBACK") time = times[0];
                    block = false;
                    points = 0;
                }
                else if (text.starts_with("SAVEPOINT")) {
                    points++;
                    times.push_back(time);
                }
                else if (text.starts_with("ROLLBACK TO")) {
                    points = std::stoi(text.substr(13)) + 1;
                    times.resize(size_t(points) + 1);
                    time = times.back();
                }
                std::erase_if(there, [&](const auto& v) { return rows(*db, std::format("SELECT count(*) FROM pg_class WHERE relname = '{}'", v.first)) == "0"; });
                time = view_time(*db, "time").value_or(time);
                const auto until = view_time(*db, "next_due");
                for (const auto& [name, its]: there) {
                    REQUIRE(differs(*db, name, its, time) == "");
                    // Nothing is due before `next_due`.
                    if (until && *until > time) REQUIRE(differs(*db, name, its, *until - 1) == "");
                    if (text == "-- tick" && now >= time) REQUIRE(differs(*db, name, its, now) == "");
                    compared++;
                    with_rows += rows(*db, std::format("SELECT count(*) FROM {}", name)) != "0";
                }
                if (due && until) REQUIRE(*due == *until);
                // A time is that of views: with the last one that has now() it goes, and the next one begins with the clock's.
                if (std::ranges::none_of(there, [](const auto& v) { return v.second.contains("now()"); })) last.reset();
                const bool known = rows(*db, "SELECT count(time) FROM memoria_view_circuit") == "1";
                if (last && known && !block && text != "ROLLBACK" && !text.starts_with("REFRESH")) REQUIRE(time >= *last);      // T2
                if (known && !block) last = time;
            }
            if (!block) {
                const auto s = rows(*db, "SELECT from_state FROM memoria_view_circuit");
                taken += !s.empty() && s != "0";
            }
        }
    }
    INFO(compared << " compared, " << with_rows << " with rows, " << moved << " ticks, " << taken << " from the store");
    CHECK(compared > 80 * (to - from + 1) * 3);
    CHECK(with_rows > compared / 3);
    CHECK(taken > 0);
}

TEST_CASE("views by the time: one way to a time", "[sql][views-time][law]")
{
    for (uint64_t seed = 1; seed <= 6; seed++) {
        Random r{std::mt19937_64(seed * 1000 + 5)};
        auto a = Database::open(), b = Database::open();
        REQUIRE((a && b));
        for (auto* db: {&*a, &*b}) {
            make_tables(*db);
            tick(*db, T0);
        }
        std::string told;
        std::vector<std::string> queries;
        for (int i = 0; i < 4; i++) {
            queries.push_back(query(r, "ev"));
            for (auto* db: {&*a, &*b}) exec(*db, std::format("CREATE MATERIALIZED VIEW q{} WITH (incremental = true) AS {}", i, queries.back()));
            told += queries.back() + "\n";
        }
        for (int i = 0; i < 12; i++) {
            const auto text = change(r);
            for (auto* db: {&*a, &*b}) exec(*db, text);
        }
        for (int t = 0; t < 90; t += 1 + r.upto(4)) tick(*a, T0 + t * Second);
        tick(*a, T0 + 90 * Second);
        tick(*b, T0 + 90 * Second);
        INFO(seed << "\n" << told);
        for (int i = 0; i < 4; i++) {
            const auto of = std::format("SELECT * FROM q{} ORDER BY 1, 2", i);
            CHECK(rows(*a, of) == rows(*b, of));
            CHECK(differs(*b, std::format("q{}", i), queries[size_t(i)], T0 + 90 * Second) == "");
        }
    }
}
