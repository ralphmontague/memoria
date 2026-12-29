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

// A sort under a LIMIT keeps LIMIT + OFFSET rows (docs/sql-top-n.md): T1 and
// T3 against the whole sort sliced, on random rows with ties and nulls, the
// bounds small (many trims) and large (none).

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <cstdio>
#include <cstdlib>
#include <format>
#include <random>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::sql;

namespace {

void exec(Database& db, std::string_view text)
{
    auto r = db.exec(text);
    if (!r) FAIL(to_string(r.error()));
}

std::vector<std::string> rows(Database& db, const std::string& text)
{
    auto st = db.prepare(text);
    if (!st) FAIL(text << ": " << to_string(st.error()));
    std::vector<std::string> r;
    while (true) {
        auto more = st->step();
        if (!more) FAIL(text << ": " << to_string(more.error()));
        if (!*more) break;
        std::string line;
        for (size_t c = 0; c < st->column_count(); c++) {
            line += (c ? "|" : "") + format(st->column(c)).value_or("NULL");
        }
        r.push_back(line);
    }
    return r;
}

std::vector<std::string> slice(const std::vector<std::string>& all, size_t offset, size_t limit)
{
    std::vector<std::string> r;
    for (size_t i = offset; i < all.size() && i < offset + limit; i++) r.push_back(all[i]);
    return r;
}

}

TEST_CASE("sql top-N: T1, T3 against the whole sort", "[sql][top-n]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(id int PRIMARY KEY, a int, b text, f float8)");
    std::mt19937 rng(20261213);
    const int n = 6000;
    for (int from = 0; from < n; from += 500) {
        std::string ins = "INSERT INTO t VALUES ";
        for (int i = from; i < from + 500; i++) {
            const int a = int(rng() % 40);
            const bool a_null = rng() % 11 == 0;
            const int f = int(rng() % 9);
            ins += std::format("{}({}, {}, '{}', {})", i > from ? ", " : "", i,
                a_null ? std::string("NULL") : std::to_string(a),
                std::string(1, char('a' + rng() % 5)) + std::to_string(rng() % 7),
                f == 0 ? std::string("'NaN'") : f == 1 ? std::string("NULL") : std::format("{}.5", int(rng() % 30) - 15));
        }
        exec(*db, ins);
    }
    const char* orders[] = {
        "a",                       // ties: the input's order kept
        "a DESC",
        "a NULLS FIRST",
        "a DESC NULLS LAST",
        "b, a DESC",
        "f",                       // NaN after the numbers, NULL last
        "f DESC NULLS LAST, id",
        "a % 7, b DESC",           // an expression's key
        "length(b) DESC, f NULLS FIRST",
    };
    const std::pair<int, int> bounds[] = {
        {1, 0}, {5, 0}, {5, 3}, {10, 2000}, {100, 0}, {1029, 1}, {3000, 500}, {5999, 0}, {6000, 0}, {10000, 0}, {7, 5995},
    };
    for (const char* o: orders) {
        const std::string q = std::format("SELECT id, a, b, f FROM t ORDER BY {}", o);
        const auto all = rows(*db, q);
        REQUIRE(all.size() == size_t(n));
        for (auto [limit, offset]: bounds) {
            INFO(q << " LIMIT " << limit << " OFFSET " << offset);
            CHECK(rows(*db, std::format("{} LIMIT {} OFFSET {}", q, limit, offset)) == slice(all, size_t(offset), size_t(limit)));
        }
        INFO(q);
        CHECK(rows(*db, q + " LIMIT ALL") == all);
        CHECK(rows(*db, q + " OFFSET 5990") == slice(all, 5990, 100));
        CHECK(rows(*db, q + " LIMIT 0").empty());
        CHECK(rows(*db, q + " LIMIT NULL OFFSET 3") == slice(all, 3, size_t(n)));
    }
    // Over a join, a set operation, a parameter's LIMIT, a correlated subquery.
    {
        const std::string q = "SELECT x.id, y.b FROM t x JOIN t y ON y.id = x.id + 1 ORDER BY y.b DESC, x.a";
        const auto all = rows(*db, q);
        CHECK(rows(*db, q + " LIMIT 13 OFFSET 2") == slice(all, 2, 13));
    }
    {
        const std::string q = "SELECT a FROM t UNION ALL SELECT a + 1 FROM t ORDER BY 1 DESC";
        const auto all = rows(*db, q);
        CHECK(rows(*db, q + " LIMIT 40") == slice(all, 0, 40));
    }
    {
        auto st = db->prepare("SELECT id FROM t ORDER BY b, id DESC LIMIT $1 OFFSET $2");
        REQUIRE(st);
        REQUIRE(st->bind(1, Value::of_int(TypeId::int8, 4)));
        REQUIRE(st->bind(2, Value::of_int(TypeId::int8, 10)));
        std::vector<std::string> got;
        while (st->step().value_or(false)) got.push_back(format(st->column(0)).value_or("NULL"));
        CHECK(got == slice(rows(*db, "SELECT id FROM t ORDER BY b, id DESC"), 10, 4));
    }
    CHECK(rows(*db, "SELECT id, (SELECT u.id FROM t u WHERE u.a = t.a ORDER BY u.f DESC NULLS LAST, u.id LIMIT 1) AS best FROM t WHERE id < 50 ORDER BY id") ==
          rows(*db, "SELECT id, (SELECT min(u.id) FROM t u WHERE u.a = t.a AND u.f IS NOT DISTINCT FROM (SELECT max(v.f) FROM t v WHERE v.a = t.a)) AS best FROM t WHERE id < 50 ORDER BY id"));
}

// FETCH FIRST n ROWS WITH TIES (docs/system-review.md, X-R4): LIMIT n and then
// the rows equal to the n-th on the ORDER BY keys, against the whole sort; in
// memory and spilled (work_mem 64kB), the keys with NULLs and NaN.
TEST_CASE("sql top-N: FETCH FIRST WITH TIES against the whole sort", "[sql][top-n]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(id int PRIMARY KEY, a int, b text, f float8)");
    exec(*db, "INSERT INTO t SELECT x, CASE WHEN x % 13 = 0 THEN NULL ELSE (x * 7919) % 37 END, "
              "chr(97 + (x * 31) % 5) || ((x * 17) % 3)::text, CASE x % 9 WHEN 0 THEN 'NaN' WHEN 1 THEN NULL ELSE ((x * 53) % 11)::float8 END "
              "FROM generate_series(1, 4000) x");
    // An order and its keys, as one text a row's ties share.
    const std::pair<const char*, const char*> orders[] = {
        {"a", "a"}, {"a DESC NULLS LAST", "a"}, {"b, a DESC", "b, a"}, {"f", "f"}, {"a % 5, f DESC", "a % 5, f"},
        {"id", "id"},
    };
    const std::pair<int, int> bounds[] = {{1, 0}, {3, 0}, {7, 11}, {100, 0}, {150, 3800}, {3999, 0}, {4000, 0}, {5000, 0}, {1, 3999}};
    for (const char* mem: {"4MB", "64kB"}) {
        exec(*db, std::format("SET work_mem = '{}'", mem));
        for (auto [o, keys]: orders) {
            const std::string q = std::format("SELECT id, a, b, f FROM t ORDER BY {}", o);
            const auto all = rows(*db, q);
            const auto all_keys = rows(*db, std::format("SELECT ROW({})::text FROM t ORDER BY {}", keys, o));
            REQUIRE(all.size() == 4000);
            REQUIRE(all_keys.size() == 4000);
            for (auto [limit, offset]: bounds) {
                auto want = slice(all, size_t(offset), size_t(limit));
                const size_t last = size_t(offset + limit) - 1;
                for (size_t i = last + 1; last < all.size() && i < all.size() && all_keys[i] == all_keys[last]; i++) want.push_back(all[i]);
                INFO(mem << ": " << q << " OFFSET " << offset << " FETCH FIRST " << limit << " ROWS WITH TIES");
                CHECK(rows(*db, std::format("{} OFFSET {} FETCH FIRST {} ROWS WITH TIES", q, offset, limit)) == want);
            }
        }
    }
    exec(*db, "SET work_mem = '4MB'");
    // The keys not selected, DISTINCT, a set operation, FETCH FIRST ROW.
    CHECK(rows(*db, "SELECT id FROM t WHERE id <= 20 ORDER BY id % 4 FETCH FIRST 2 ROWS WITH TIES").size() == 5);
    CHECK(rows(*db, "SELECT DISTINCT a % 3 FROM t ORDER BY 1 NULLS FIRST FETCH FIRST ROW WITH TIES") == std::vector<std::string>{"NULL"});
    CHECK(rows(*db, "SELECT id % 2 FROM t WHERE id <= 10 UNION ALL SELECT 0 ORDER BY 1 FETCH NEXT 1 ROW WITH TIES").size() == 6);
    CHECK(rows(*db, "SELECT id FROM t ORDER BY a FETCH FIRST 0 ROWS WITH TIES").empty());
    // PostgreSQL's errors: no ORDER BY; a NULL count.
    for (const char* bad: {"SELECT id FROM t FETCH FIRST 2 ROWS WITH TIES",
                           "SELECT id FROM t UNION SELECT 1 FETCH FIRST 2 ROWS WITH TIES"}) {
        auto st = db->prepare(bad);
        REQUIRE(!st);
        CHECK(sqlstate(st.error()) == "42601");
    }
    auto st = db->prepare("SELECT id FROM t ORDER BY a FETCH FIRST (SELECT NULL::int) ROWS WITH TIES");
    REQUIRE(st);
    auto r = st->step();
    REQUIRE(!r);
    CHECK(sqlstate(r.error()) == "2201W");
}

// The cost probe (docs/sql-top-n.md, Costs): MEMORIA_TOPN_ROWS rows, ORDER BY a
// random key LIMIT MEMORIA_TOPN_LIMIT (0: no LIMIT, the whole sort read). Under
// `perf stat -e instructions:u`.
TEST_CASE("sql top-N: cost probe", "[.][top-n-cost]")
{
    const char* n = std::getenv("MEMORIA_TOPN_ROWS");
    const char* l = std::getenv("MEMORIA_TOPN_LIMIT");
    const int64_t count = n ? std::atoll(n) : 1000000, limit = l ? std::atoll(l) : 10;
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, std::format("CREATE TABLE t AS SELECT x AS k, md5(x::text) AS s FROM generate_series(1, {}) x", count));
    const std::string q = limit > 0 ? std::format("SELECT k, s FROM t ORDER BY s LIMIT {}", limit) : "SELECT k, s FROM t ORDER BY s";
    auto st = db->prepare(limit >= 0 ? q : "SELECT count(*) FROM t");
    REQUIRE(st);
    size_t got = 0;
    while (st->step().value_or(false)) got++;
    std::printf("rows %lld limit %lld got %zu\n", (long long)count, (long long)limit, got);
}

// ---- An index's order (docs/sql-top-n.md): the same rows as from a table without indexes, but for which of the rows with
// equal keys.

namespace {

struct Ordered {
    std::string where, order;     // `order`'s columns are `keys`
    std::string keys;
    bool by_index{};
};

// The rows' keys are those of the whole sort's rows, and each row is one of them, given once.
void check_order(Database& db, const Ordered& q, size_t limit, size_t offset, const std::string& more = "")
{
    const std::string tail = std::format("{} ORDER BY {}", q.where, q.order);
    INFO("WHERE.. " << tail << " LIMIT " << limit << " OFFSET " << offset);
    const auto keys = rows(db, std::format("SELECT {} FROM bare {}", q.keys, tail));
    const auto got = rows(db, std::format("SELECT {} FROM t {} LIMIT {} OFFSET {}{}", q.keys, tail, limit, offset, more));
    REQUIRE(got == slice(keys, offset, limit));
    const auto ids = rows(db, std::format("SELECT count(*), count(DISTINCT id), count(*) FILTER (WHERE s.k IS NOT DISTINCT FROM (SELECT ROW({}, 0)::text FROM bare "
                                          "WHERE bare.id = s.id)) FROM (SELECT id, ROW({}, 0)::text AS k FROM t {} LIMIT {} OFFSET {}) s",
                                          q.keys, q.keys, tail, limit, offset));
    REQUIRE(ids == std::vector<std::string>{std::format("{0}|{0}|{0}", got.size())});
}

bool by_index(Database& db, const std::string& text)
{
    for (const auto& l: rows(db, "EXPLAIN " + text)) {
        if (l.find("; by index (") != std::string::npos) return true;
    }
    return false;
}

}

TEST_CASE("sql top-N: an index's order gives the rows of the sort", "[sql][top-n][index-order]")
{
    auto opened = Database::open();
    REQUIRE(opened);
    auto& db = *opened;
    exec(db, "CREATE TYPE mood AS ENUM ('sad', 'ok', 'happy')");
    exec(db, "ALTER TYPE mood ADD VALUE 'angry' BEFORE 'sad'");
    const std::string cols = "kind int NOT NULL, a int, b text, n numeric, f float8, at timestamptz, m mood, i interval, arr int[], c char(5), u uuid, j jsonb, bin bytea";
    const bool clustered = GENERATE(true, false);
    exec(db, std::format("CREATE TABLE t(id int {}, {})", clustered ? "PRIMARY KEY" : "NOT NULL", cols));
    exec(db, std::format("CREATE TABLE bare(id int, {})", cols));
    if (!clustered) exec(db, "CREATE UNIQUE INDEX ON t(id)");
    for (const char* ix: {"a", "a, b", "b", "n", "f", "at", "m", "i", "arr", "c", "u", "j", "bin", "kind, a", "kind, a, b", "kind, id"}) {
        exec(db, std::format("CREATE INDEX ON t({})", ix));
    }
    // More than 1,024 rows, so that a read in vain changes over to the sort.
    exec(db, R"(INSERT INTO bare SELECT (g * 7919) % 4001, g % 7, nullif(g * 31 % 53, 0), CASE WHEN g % 11 > 0 THEN chr(97 + g % 5) || repeat('z', g % 3) || g % 17 END,
        CASE g % 13 WHEN 0 THEN NULL WHEN 1 THEN 'NaN' WHEN 2 THEN 0 ELSE ((g * 37 % 1000) - 500)::numeric / (g % 9 + 1) END,
        CASE g % 13 WHEN 0 THEN NULL WHEN 1 THEN 'NaN' WHEN 2 THEN '-Infinity' WHEN 3 THEN '-0' WHEN 4 THEN 0 ELSE (g * 37 % 1000 - 500) / 3.0 END,
        CASE WHEN g % 10 > 0 THEN timestamptz '2026-01-01 00:00Z' + (g * 577 % 4000 - 2000) * interval '1 hour' END,
        CASE g % 5 WHEN 0 THEN 'sad' WHEN 1 THEN 'ok' WHEN 2 THEN 'happy' WHEN 3 THEN 'angry' END::mood,
        CASE WHEN g % 9 > 0 THEN (g * 13 % 100 - 50) * interval '1 day' + (g % 48) * interval '1 hour' END,
        CASE g % 6 WHEN 0 THEN NULL WHEN 1 THEN '{}' WHEN 2 THEN ARRAY[g % 10] WHEN 3 THEN ARRAY[g % 10, NULL] ELSE ARRAY[g % 10, g % 3, 1] END,
        CASE WHEN g % 8 > 0 THEN repeat(chr(97 + g % 4), g % 5) END, md5(g::text)::uuid,
        CASE g % 7 WHEN 0 THEN NULL WHEN 1 THEN to_jsonb(g % 20) WHEN 2 THEN to_jsonb(chr(97 + g % 9)) WHEN 3 THEN jsonb_build_object('k', g % 5) ELSE jsonb_build_array(g % 4, g % 3) END,
        CASE WHEN g % 12 > 0 THEN decode(md5((g % 900)::text), 'hex') END
        FROM generate_series(1, 4000) g)");
    exec(db, "INSERT INTO t SELECT * FROM bare");
    // Row numbers that are gone, and rows that moved.
    for (const char* x: {"bare", "t"}) {
        exec(db, std::format("DELETE FROM {} WHERE id % 9 = 4", x));
        exec(db, std::format("UPDATE {} SET a = a + 1, b = b || b || b WHERE id % 14 = 3", x));
    }

    const size_t limits[] = {1, 3, 40, 1500, 5000};
    size_t k = 0;
    for (const char* c: {"id", "a", "b", "n", "f", "at", "m", "i", "arr", "c", "u", "j", "bin"}) {
        for (const char* d: {"", " DESC"}) {
            // Values that are equal and look different: 1.5 and 1.50, 0 and -0, a day and 24 hours.
            const std::string name = c;
            const Ordered q{"", name + d, name == "n" ? "round(n, 6)" : name == "f" ? "f + 0" : name == "i" ? "extract(epoch FROM i)" : name};
            CHECK(by_index(db, std::format("SELECT * FROM t ORDER BY {} LIMIT 5", q.order)));
            for (size_t l: limits) check_order(db, q, l, k++ % 3 * 11);
            check_order(db, {"WHERE id % 97 = 5", q.order, q.keys}, 7, 0);       // few: it changes over
            check_order(db, {"WHERE id % 3 = 1", q.order, q.keys}, 900, 5);      // in the middle of the rows
            check_order(db, {"WHERE kind = 3 AND id % 2 = 0", q.order, q.keys}, 20, 1);
        }
    }
    const Ordered more[] = {
        {"", "a, b", "a, b", true},
        {"", "a DESC, b DESC", "a, b", true},
        {"", "a, b DESC", "a, b", false},
        {"", "a NULLS FIRST", "a", false},
        {"", "a DESC NULLS LAST", "a", false},
        {"", "id NULLS FIRST", "id", true},                                       // it has no NULLs
        {"", "id, a, b DESC", "id, a, b", true},                                  // nothing left to order
        {"WHERE kind = 3", "a", "a", true},
        {"WHERE kind = 3", "a DESC, b DESC", "a, b", true},
        {"WHERE kind = 3", "kind DESC, a", "kind, a", true},
        {"WHERE kind = 3", "a, kind DESC, b", "a, kind, b", true},
        {"WHERE kind = 3 AND a > 10", "a", "a", true},
        {"WHERE kind = 3 AND a >= 10 AND a < 30", "a DESC", "a", true},
        {"WHERE kind = 3 AND a <= 10", "a DESC", "a", true},
        {"WHERE a > 10", "a", "a", true},
        {"WHERE a > 10 AND a <= 20", "a DESC, b DESC", "a, b", true},
        {"WHERE a < 0", "a", "a", true},
        {"WHERE a > 1000", "a DESC", "a", true},
        {"WHERE id > 3990", "id", "id", true},
        {"WHERE id >= 100 AND id < 200", "id DESC", "id", true},
        {"WHERE id > 2147483646", "id", "id", true},
        {"WHERE b > 'cz'", "b", "b", true},
        {"WHERE b <= 'cz3'", "b DESC", "b", true},
        {"WHERE kind = 3 AND id > 700", "id", "id", true},
        {"WHERE a = 5", "id", "id", false},                                       // the rows of 5 are few
        {"WHERE a > 40", "id", "id", false},
        {"WHERE a IN (3, 5)", "a", "a", false},
        {"", "a + 0", "a", false},
    };
    for (const auto& q: more) {
        INFO(q.where << " ORDER BY " << q.order);
        CHECK(by_index(db, std::format("SELECT * FROM t {} ORDER BY {} LIMIT 5", q.where, q.order)) == q.by_index);
        for (size_t l: limits) {
            check_order(db, q, l, 0);
            check_order(db, q, l, 33);
        }
    }
    CHECK_FALSE(by_index(db, "SELECT * FROM t ORDER BY a"));
    CHECK_FALSE(by_index(db, "SELECT * FROM t ORDER BY a OFFSET 3"));
}

TEST_CASE("sql top-N: an index's order, where it stands and what it reads", "[sql][top-n][index-order]")
{
    auto opened = Database::open();
    REQUIRE(opened);
    auto& db = *opened;
    exec(db, "CREATE TABLE q(id bigserial PRIMARY KEY, kind int NOT NULL, body text)");
    exec(db, "CREATE INDEX ON q(kind, id)");
    exec(db, "INSERT INTO q(kind, body) SELECT g % 10, 'm' || g FROM generate_series(1, 20000) g");
    using R = std::vector<std::string>;

    // Rows that nobody asks for are not read: at one of them the condition fails.
    CHECK(rows(db, "SELECT id FROM q WHERE 1 / (id - 5000) = 0 ORDER BY id LIMIT 2") == R{"1", "2"});
    CHECK(rows(db, "SELECT id FROM q WHERE 1 / (id - 5000) = 0 ORDER BY id DESC LIMIT 2 OFFSET 1") == R{"19999", "19998"});
    CHECK(rows(db, "SELECT id FROM q WHERE kind = 1 AND 1 / (id - 5001) = 0 ORDER BY id LIMIT 2") == R{"1", "11"});
    CHECK(rows(db, "SELECT id FROM q WHERE id > 5000 AND 1 / (id - 10000) = 0 ORDER BY id LIMIT 1") == R{"5001"});

    // Under a view, a subquery, a CTE, each row's subquery, a lock, a parameter, WITH TIES.
    exec(db, "CREATE VIEW v AS SELECT id AS number, body || '!' AS body FROM q WHERE body <> 'm1'");
    CHECK(by_index(db, "SELECT body FROM v ORDER BY number LIMIT 1"));
    CHECK(rows(db, "SELECT body FROM v ORDER BY number LIMIT 2") == R{"m2!", "m3!"});
    CHECK(by_index(db, "WITH c AS (SELECT * FROM q) SELECT * FROM c ORDER BY id LIMIT 1"));
    CHECK(by_index(db, "SELECT id FROM q ORDER BY id LIMIT 1 FOR UPDATE SKIP LOCKED"));
    CHECK(rows(db, "SELECT k, (SELECT id FROM q WHERE kind = k ORDER BY id DESC LIMIT 1) FROM generate_series(1, 3) k") == R{"1|19991", "2|19992", "3|19993"});
    CHECK(rows(db, "SELECT k, x.id FROM generate_series(0, 2) k, LATERAL (SELECT id FROM q WHERE kind = k ORDER BY id LIMIT 2) x ORDER BY k, x.id")
          == R{"0|10", "0|20", "1|1", "1|11", "2|2", "2|12"});
    CHECK(rows(db, "SELECT kind FROM q ORDER BY kind DESC FETCH FIRST 1 ROW WITH TIES").size() == 2000);
    CHECK(rows(db, "SELECT id FROM q ORDER BY id LIMIT NULL").size() == 20000);
    CHECK(rows(db, "SELECT id FROM q WHERE false ORDER BY id LIMIT 3").empty());

    // A queue as PostgreSQL's clients make it: each message once, in its order, rows put meanwhile.
    std::string taken;
    for (int i = 1; i <= 50; i++) {
        exec(db, "INSERT INTO q(kind, body) VALUES (0, 'new')");
        const auto r = rows(db, "DELETE FROM q WHERE id = (SELECT id FROM q ORDER BY id FOR UPDATE SKIP LOCKED LIMIT 1) RETURNING id");
        REQUIRE(r == R{std::to_string(i)});
    }
    CHECK(rows(db, "DELETE FROM q WHERE id IN (SELECT id FROM q ORDER BY id DESC LIMIT 3) RETURNING id").size() == 3);
    CHECK(rows(db, "SELECT min(id), max(id), count(*) FROM q") == R{"51|20047|19997"});
    // What the statement itself writes is not read again.
    exec(db, "INSERT INTO q(kind, body) SELECT kind, body FROM q ORDER BY id DESC LIMIT 100");
    CHECK(rows(db, "SELECT count(*) FROM q") == R{"20097"});
    exec(db, "UPDATE q SET kind = 77 WHERE id IN (SELECT id FROM q WHERE kind = 7 ORDER BY id LIMIT 5)");
    CHECK(rows(db, "SELECT id FROM q WHERE kind = 77 ORDER BY id LIMIT 9") == R{"57", "67", "77", "87", "97"});

    // In a transaction, its own rows; a temporary table; a rollback.
    exec(db, "BEGIN");
    exec(db, "DELETE FROM q WHERE id < 100");
    CHECK(rows(db, "SELECT id FROM q ORDER BY id LIMIT 1") == R{"100"});
    exec(db, "ROLLBACK");
    CHECK(rows(db, "SELECT id FROM q ORDER BY id LIMIT 1") == R{"51"});
    exec(db, "CREATE TEMP TABLE tq(id int PRIMARY KEY, x int)");
    exec(db, "CREATE INDEX ON tq(x)");
    exec(db, "INSERT INTO tq SELECT g, g * 7 % 101 FROM generate_series(1, 3000) g");
    CHECK(by_index(db, "SELECT x FROM tq ORDER BY x DESC LIMIT 1"));
    CHECK(rows(db, "SELECT x FROM tq ORDER BY x DESC LIMIT 1") == R{"100"});

    // Not a partitioned table's, nor an index's of some rows or of expressions.
    exec(db, "CREATE TABLE p(id int PRIMARY KEY, x int) PARTITION BY RANGE (id)");
    exec(db, "CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (0) TO (100)");
    exec(db, "CREATE TABLE p2 PARTITION OF p FOR VALUES FROM (100) TO (200)");
    exec(db, "INSERT INTO p SELECT g, -g FROM generate_series(1, 199) g");
    CHECK(rows(db, "SELECT id FROM p ORDER BY id DESC LIMIT 2") == R{"199", "198"});
    exec(db, "CREATE TABLE h(x int, y int)");
    exec(db, "CREATE INDEX ON h(x) WHERE y > 0");
    exec(db, "CREATE INDEX ON h((x + y))");
    exec(db, "INSERT INTO h VALUES (1, 0), (2, 1), (3, 1)");
    CHECK(rows(db, "SELECT x FROM h ORDER BY x LIMIT 1") == R{"1"});
    CHECK(rows(db, "SELECT x FROM h ORDER BY x + y DESC LIMIT 1") == R{"3"});

    // An index has the order of the bytes, not a language's.
    exec(db, "CREATE TABLE w(x text COLLATE \"en-x-icu\", y text)");
    exec(db, "CREATE INDEX ON w(x)");
    exec(db, "CREATE INDEX ON w(y)");
    exec(db, "INSERT INTO w VALUES ('b', 'b'), ('a', 'a'), ('B', 'B')");
    CHECK_FALSE(by_index(db, "SELECT x FROM w ORDER BY x LIMIT 1"));
    CHECK(rows(db, "SELECT x FROM w ORDER BY x LIMIT 3") == R{"a", "b", "B"});
    CHECK(rows(db, "SELECT x FROM w ORDER BY x COLLATE \"C\" LIMIT 1") == R{"B"});
    CHECK(by_index(db, "SELECT y FROM w ORDER BY y LIMIT 1"));
    CHECK(rows(db, "SELECT y FROM w ORDER BY y LIMIT 1") == R{"B"});
    CHECK_FALSE(by_index(db, "SELECT y FROM w ORDER BY y COLLATE \"en-x-icu\" LIMIT 1"));
}
