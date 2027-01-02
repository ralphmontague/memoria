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

// Series 9 of the adversarial review (docs/system-review.md): the defects it
// found in the SQL engine, each a case here.

#include <memoria/fibers/fiber.hpp>
#include <memoria/fibers/scheduler.hpp>
#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <thread>

using namespace memoria;
using namespace memoria::sql;

namespace {

std::string repeat(std::string_view s, int n)
{
    std::string r;
    r.reserve(s.size() * size_t(n));
    for (int i = 0; i < n; i++) r += s;
    return r;
}

// The first row's first column, or the error's SQL state.
std::string run(Database& db, const std::string& text)
{
    auto st = db.prepare(text);
    if (!st) return "error " + sqlstate(st.error());
    auto more = st->step();
    if (!more) return "error " + sqlstate(more.error());
    if (!*more) return "no rows";
    return format(st->column(0)).value_or("NULL");
}

// The nesting that fits: a sanitizer's frames are four to five times larger
// (docs/system-review.md X-R10), its build takes less.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr int Fits = 10, FitsSmall = 1;
#else
constexpr int Fits = 100, FitsSmall = 5;
#endif

}

namespace {

// A text that nests, and what it is in the middle.
struct Nests {
    const char *name, *before, *begin, *middle, *end, *after;
    std::string of(int n) const { return before + repeat(begin, n) + middle + repeat(end, n) + after; }
};

// What the grammar has that can be in itself, or is a tree as deep as it is long.
constexpr Nests AllThatNests[] = {
    {"parentheses", "SELECT ", "(", "1", ")", ""},
    {"not closed", "SELECT ", "(", "1", "", ""},
    {"CASE", "SELECT ", "CASE WHEN true THEN ", "1", " END", ""},
    {"CASE in parentheses", "SELECT ", "CASE WHEN true THEN (", "1", ") END", ""},
    {"calls", "SELECT ", "abs(", "1", ")", ""},
    {"casts", "SELECT ", "CAST(", "1", " AS int)", ""},
    {"casts behind", "SELECT 1", "::int", "", "", ""},
    {"minus", "SELECT ", "- ", "1", "", ""},
    {"NOT", "SELECT ", "NOT ", "true", "", ""},
    {"a sum", "SELECT 1", " + 1", "", "", ""},
    {"ANDs", "SELECT true", " AND true", "", "", ""},
    {"IS NULL", "SELECT 1", " IS NULL", "", "", ""},
    {"arrays", "SELECT ", "ARRAY[", "1", "]", ""},
    {"rows", "SELECT (", "ROW(", "1", ")", ") IS NULL"},        // its text has twice as many quotes with each level
    {"subscripts", "SELECT ", "(ARRAY[1])[", "1", "]", ""},
    {"subscripts behind", "SELECT (ARRAY[1])", "[1]", "", "", ""},
    {"fields", "SELECT (ROW(1))", ".f1", "", "", ""},
    {"subqueries", "SELECT ", "(SELECT ", "1", ")", ""},
    {"EXISTS", "SELECT ", "EXISTS (SELECT 1 WHERE ", "true", ")", ""},
    {"IN", "SELECT 1 WHERE ", "1 IN (SELECT 1 WHERE ", "true", ")", ""},
    {"FROM", "SELECT * FROM ", "(SELECT * FROM ", "(SELECT 1 AS a) x", ") x", ""},
    {"LATERAL", "SELECT * FROM ", "LATERAL (SELECT * FROM ", "(SELECT 1 AS a) x", ") x", ""},
    {"joins in parentheses", "SELECT 1 FROM ", "(", "(SELECT 1) x", " CROSS JOIN (SELECT 1) y)", ""},
    {"joins to the right", "SELECT 1 FROM ", "(SELECT 1) x CROSS JOIN (", "(SELECT 1) y", ")", ""},
    {"joins", "SELECT 1 FROM (SELECT 1) x", " CROSS JOIN (SELECT 1) y", "", "", ""},
    {"UNIONs", "SELECT 1", " UNION SELECT 1", "", "", ""},
    {"UNIONs in parentheses", "", "(", "SELECT 1", " UNION SELECT 1)", ""},
    {"queries in parentheses", "", "(", "SELECT 1", ")", ""},
    {"WITH", "", "WITH a AS (", "SELECT 1", ") SELECT 1", ""},
    {"WITH that writes", "", "WITH a AS (", "INSERT INTO t VALUES (1) RETURNING a", ") INSERT INTO t VALUES (1) RETURNING a", ""},
    {"GROUPING SETS", "SELECT count(*) FROM t GROUP BY ", "GROUPING SETS (", "a", ")", ""},
    {"JSON_TABLE", "SELECT * FROM JSON_TABLE(jsonb '{}', '$' COLUMNS (", "NESTED PATH '$' COLUMNS (", "a int", ")", "))"},
    {"a type's arrays", "SELECT NULL::int", "[]", "", "", ""},
    {"a field's fields", "UPDATE t SET a", ".b", " = 1", "", ""},
    {"a window", "SELECT ", "sum(", "1", ") OVER ()", ""},
    {"FILTER", "SELECT ", "count(*) FILTER (WHERE 0 < ", "1", ")", ""},
    {"VALUES", "", "VALUES ((", "VALUES (1)", "))", ""},
    {"functions' bodies", "", "CREATE FUNCTION f() RETURNS int LANGUAGE sql BEGIN ATOMIC ", "SELECT 1", "; END", ""},
    {"a CHECK", "CREATE TABLE u (a int CHECK (", "(", "a > 0", ")", "))"},
    {"a view", "CREATE VIEW v AS ", "(", "SELECT 1", ")", ""},
    {"comments", "SELECT 1 ", "/*", "", "*/", ""},
};

// None of them ends the process, on a stack of `stack` bytes.
void nests(size_t stack, std::initializer_list<int> levels)
{
    std::vector<std::string> odd;
    bool joined = false;
    size_t deep = 0;
    std::thread t([&] {
        fibers::Scheduler scheduler;
        fibers::fiber f(fibers::attributes{"nests", stack}, [&] {
            auto db = Database::open();
            if (!db || !db->exec("CREATE TABLE t(a int)")) return;
            for (const auto& x: AllThatNests) for (const int n: levels) {
                const auto r = run(*db, x.of(n));
                deep += r == "error 54001";
                // An internal error, or memory that is gone.
                if (r.starts_with("error XX") || r.starts_with("error 53")) odd.push_back(std::format("{}, {} levels: {}", x.name, n, r));
            }
            if (run(*db, "SELECT 7") != "7") odd.push_back("the session does not go on");
        });
        joined = bool(f.join());   // checked here, not on this thread
    });
    t.join();
    CHECK(joined);
    CHECK(odd == std::vector<std::string>{});
    CHECK(deep > 20);
}

}

TEST_CASE("X-R10: a statement nests as deep as memory lets it, and is 54001 after that", "[sql][system-review]")
{
    auto db = Database::open();
    REQUIRE(db);
    // The parser has its frames in the heap (Logos's ADR 0070), and a limit of bytes. What comes after it is bounded by the stack.
    CHECK(run(*db, "SELECT " + repeat("(", 1000000) + "1" + repeat(")", 1000000)) == "error 54001");
    CHECK(run(*db, "SELECT " + repeat("CASE WHEN true THEN ", 3000) + "1" + repeat(" END", 3000)) == "error 54001");
    // A chain of UNIONs: the lowering's recursion over set operations.
    CHECK(run(*db, "SELECT 1" + repeat(" UNION SELECT 1", 20000)) == "error 54001");
    // What fits is taken, and the session goes on.
    CHECK(run(*db, "SELECT " + repeat("CASE WHEN true THEN ", Fits) + "7" + repeat(" END", Fits)) == "7");
    CHECK(run(*db, "SELECT " + repeat("(", 2 * Fits) + "1" + repeat(")", 2 * Fits)) == "1");
    CHECK(run(*db, "SELECT count(*) FROM (SELECT 1" + repeat(" UNION ALL SELECT 1", 2 * Fits) + ") t") == std::to_string(2 * Fits + 1));
}

TEST_CASE("X-R10: whatever nests, on a server's stack", "[sql][system-review]") { nests(8u << 20, {30, 300, 1000, 3000, 20000}); }

// A caller's fiber (or thread) of 1 MiB: the engine's 2 MiB budget gives way to the stack's end.
TEST_CASE("X-R10: whatever nests, on a small stack", "[sql][system-review]") { nests(1u << 20, {1, 10, 30, 60, 100, 200, 500, 2000, 20000}); }

TEST_CASE("X-R10: a statement on a small stack: its end, not MaxStackDepth, bounds the recursion", "[sql][system-review]")
{
    std::string deep, chain, small;
    bool joined = false;
    std::thread t([&] {
        fibers::Scheduler scheduler;
        fibers::fiber f(fibers::attributes{"small stack", 1u << 20}, [&] {
            auto db = Database::open();
            if (!db) return;
            deep = run(*db, "SELECT " + repeat("(", 20000) + "1" + repeat(")", 20000));
            chain = run(*db, "SELECT 1" + repeat(" + 1", 20000));
            small = run(*db, "SELECT " + repeat("(", FitsSmall) + "1" + repeat(")", FitsSmall));
        });
        joined = bool(f.join());   // checked here, not on this thread
    });
    t.join();
    CHECK(joined);
    CHECK(deep == "error 54001");
    CHECK(chain == "error 54001");
    CHECK(small == "1");
}

// The text of a record in a record doubles its quotes at each level: that of 30 levels would be GBs.
TEST_CASE("system review: a record's text that is too long is refused", "[sql][system-review][long-text]")
{
    auto db = Database::open();
    REQUIRE(db);
    const auto row = [](int n) { return repeat("ROW(", n) + "'a b'" + repeat(")", n); };
    CHECK(run(*db, "SELECT " + row(3)) == R"x(("(""(""""a b"""")"")"))x");
    CHECK(run(*db, "SELECT length((" + row(12) + ")::text)") == "8217");
    CHECK(run(*db, "SELECT length(concat(ARRAY[" + row(40) + "]))") == "error 54000");
    auto st = db->prepare("SELECT " + row(40));
    REQUIRE(st);
    REQUIRE(st->step());
    const auto text = text_of(st->column(0));
    REQUIRE(!text);
    CHECK(sql_message(text.error()) == "the text of a value of type record is too long");
}
