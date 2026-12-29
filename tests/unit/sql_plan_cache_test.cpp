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

// The laws of a session's kept plans (docs/sql-plan-cache-design.md) case by case: PC2 and
// PC3. PC1 is over the regression inputs, with M5's (sql_m5_test.cpp).

#include <memoria/sql/database.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/statement.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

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
    if (!r) FAIL(text << ": " << to_string(r.error()));
}

// Its rows, "error SQLSTATE" when it fails.
std::string run(Database& db, std::string_view text)
{
    auto st = db.prepare(text);
    if (!st) return "error " + sqlstate(st.error());
    std::string r;
    auto res = st->stream([&]() -> Expected<void> {
        for (size_t c = 0; c < st->column_count(); c++) r += (c ? "|" : "") + format(st->column(c)).value_or("NULL");
        r += '\n';
        return {};
    });
    return res ? r : "error " + sqlstate(res.error());
}

// The text run until its plan is kept; then it is lent.
std::string warm(Database& db, std::string_view text)
{
    run(db, text);
    run(db, text);
    const uint64_t before = db.plans_reused();
    std::string r = run(db, text);
    INFO(text);
    CHECK(db.plans_reused() == before + 1);
    return r;
}

}   // namespace

TEST_CASE("sql plan cache: a text seen twice is kept, its plan lent to one statement at a time", "[sql][plan-cache]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(k int PRIMARY KEY, s text); INSERT INTO t VALUES (1, 'a'), (2, 'b'), (3, 'c')");
    const std::string q = "SELECT s FROM t WHERE k >= $1 ORDER BY k";
    CHECK(warm(*db, "SELECT k FROM t ORDER BY k;") == "1\n2\n3\n");

    // Statements of one text at once, each with its own parameter and place: two plans are
    // kept, a third statement's is its own.
    for (int i = 0; i < 3; i++) (void)db->prepare(q);
    uint64_t before = db->plans_reused();
    auto a = db->prepare(q), b = db->prepare(q), x = db->prepare(q);
    REQUIRE((a && b && x));
    CHECK(db->plans_reused() == before + 1);
    x = Statement();
    before = db->plans_reused();
    REQUIRE(a->bind(1, Value::of_int(TypeId::int4, 1)));
    REQUIRE(b->bind(1, Value::of_int(TypeId::int4, 3)));
    REQUIRE((a->step() && b->step()));
    CHECK(format(a->column(0)) == "a");
    CHECK(format(b->column(0)) == "c");

    // Let go in the middle of its rows, with its parameter: the next holder sees neither.
    a = Statement();
    b = Statement();
    auto c = db->prepare(q), c2 = db->prepare(q);
    REQUIRE((c && c2));
    CHECK(db->plans_reused() == before + 2);
    c2 = Statement();
    auto more = c->step();
    REQUIRE(more);
    CHECK(!*more);   // $1 is NULL

    // The parameters' types given at the prepare are part of the text's plan.
    const SqlType big[] = {SqlType{TypeId::int8}};
    const uint64_t n = db->plans_reused();
    c = Statement();
    auto d = db->prepare(q, big);
    REQUIRE(d);
    CHECK(db->plans_reused() == n);
    CHECK(d->param_type(0).id == TypeId::int8);

    // Off: nothing kept.
    db->set_plan_cache(0);
    for (int i = 0; i < 4; i++) CHECK(run(*db, "SELECT 7") == "7\n");
    CHECK(db->plans_reused() == n);
}

TEST_CASE("sql plan cache: PC2, a kept plan is not of an older catalog", "[sql][plan-cache]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(k int, s text); INSERT INTO t VALUES (1, 'a')");
    const std::string q = "SELECT * FROM t";
    CHECK(warm(*db, q) == "1|a\n");

    exec(*db, "ALTER TABLE t ADD COLUMN x int DEFAULT 5");
    CHECK(warm(*db, q) == "1|a|5\n");

    // DDL rolled back, the plan of inside the transaction too.
    exec(*db, "BEGIN; ALTER TABLE t DROP COLUMN s");
    CHECK(warm(*db, q) == "1|5\n");
    exec(*db, "ROLLBACK");
    CHECK(warm(*db, q) == "1|a|5\n");
    exec(*db, "BEGIN; ALTER TABLE t DROP COLUMN x");
    CHECK(run(*db, q) == "1|a\n");
    exec(*db, "ROLLBACK");

    // Another session's DDL.
    Database other = db->session();
    CHECK(warm(other, q) == "1|a|5\n");
    exec(*db, "ALTER TABLE t DROP COLUMN x");
    CHECK(run(other, q) == "1|a\n");

    // The search path; a temporary table over the table.
    exec(*db, "CREATE SCHEMA s2; CREATE TABLE s2.t(z int); INSERT INTO s2.t VALUES (9)");
    CHECK(warm(*db, q) == "1|a\n");
    exec(*db, "SET search_path TO s2");
    CHECK(run(*db, q) == "9\n");
    exec(*db, "RESET search_path");
    CHECK(warm(*db, q) == "1|a\n");
    exec(*db, "CREATE TEMP TABLE t(tmp int); INSERT INTO t VALUES (4)");
    CHECK(run(*db, q) == "4\n");
    exec(*db, "DROP TABLE pg_temp.t");
    CHECK(run(*db, q) == "1|a\n");

    exec(*db, "DROP TABLE t");
    CHECK(run(*db, q) == "error 42P01");
}

TEST_CASE("sql plan cache: PC2, a statement held across DDL gives back no plan of the old catalog", "[sql][plan-cache]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(k int); INSERT INTO t VALUES (1)");
    const std::string q = "SELECT * FROM t";
    CHECK(warm(*db, q) == "1\n");
    auto held = db->prepare(q);
    REQUIRE(held);
    exec(*db, "ALTER TABLE t ADD COLUMN x int DEFAULT 2");
    REQUIRE(held->step());   // bound again as it runs
    CHECK(held->column_count() == 2);
    held = Statement();
    CHECK(run(*db, q) == "1|2\n");
    CHECK(warm(*db, q) == "1|2\n");
}

TEST_CASE("sql plan cache: PC2, roles, policies and settings", "[sql][plan-cache]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(k int, who text); INSERT INTO t VALUES (1, 'pc_a'), (2, 'pc_b'); CREATE ROLE pc_a; CREATE ROLE pc_b; CREATE ROLE pc_c");
    exec(*db, "GRANT SELECT ON t TO pc_a, pc_b; ALTER TABLE t ENABLE ROW LEVEL SECURITY; CREATE POLICY p ON t USING (who = current_user)");
    const std::string q = "SELECT k FROM t ORDER BY k";
    CHECK(warm(*db, q) == "1\n2\n");   // the owner: no policy
    exec(*db, "SET ROLE pc_a");
    CHECK(warm(*db, q) == "1\n");
    exec(*db, "SET ROLE pc_b");
    CHECK(run(*db, q) == "2\n");
    exec(*db, "SET ROLE pc_c");
    CHECK(run(*db, q) == "error 42501");
    exec(*db, "RESET ROLE");
    CHECK(run(*db, q) == "1\n2\n");

    // A policy over a client's own setting, set in each transaction: the plan stays.
    exec(*db, "DROP POLICY p ON t; CREATE POLICY p ON t USING (k = current_setting('app.k')::int); SET ROLE pc_a; SET app.k = '1'");
    CHECK(warm(*db, q) == "1\n");
    const uint64_t n = db->plans_reused();
    exec(*db, "BEGIN; SET LOCAL app.k = '2'");
    CHECK(run(*db, q) == "2\n");
    CHECK(db->plans_reused() == n + 1);
    exec(*db, "COMMIT");
    CHECK(run(*db, q) == "1\n");
    exec(*db, "RESET ROLE");

    // A setting a folded cast reads.
    const std::string f = "SELECT 0.1::float8::text, (1::float8 / 3)::text";
    const std::string wide = warm(*db, f);
    exec(*db, "SET extra_float_digits = 0");
    const std::string narrow = run(*db, f);
    db->set_plan_cache(0);
    CHECK(run(*db, f) == narrow);
    exec(*db, "RESET extra_float_digits");
    CHECK(run(*db, f) == wide);
    CHECK(wide != narrow);
}

TEST_CASE("sql plan cache: PC3, an unfinished SELECT holds nothing once its statement is gone", "[sql][plan-cache]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(k int); INSERT INTO t SELECT generate_series(1, 20000)");
    const std::string q = "SELECT k FROM t ORDER BY k";
    CHECK(warm(*db, q).starts_with("1\n2\n"));
    for (int i = 0; i < 3; i++) {
        auto st = db->prepare(q);
        REQUIRE(st);
        REQUIRE(st->step());
        CHECK(format(st->column(0)) == "1");
    }
    // Its writer and its table are free.
    exec(*db, "DELETE FROM t WHERE k > 2");
    CHECK(run(*db, q) == "1\n2\n");
    exec(*db, "DROP TABLE t");
}

TEST_CASE("sql plan cache: a script's statement, its places and its parameters", "[sql][plan-cache]")
{
    auto db = Database::open();
    REQUIRE(db);
    for (int i = 0; i < 4; i++) {
        auto stmts = db->parse("SELECT ?::int + 1; SELECT ?::int + 2");
        REQUIRE((stmts && stmts->size() == 2));
        for (int k = 0; k < 2; k++) {
            auto st = db->prepare((*stmts)[size_t(k)]);
            REQUIRE(st);
            CHECK(st->param_count() == 1);
            REQUIRE(st->bind(1, Value::of_int(TypeId::int4, 10)));
            REQUIRE(st->step());
            CHECK(format(st->column(0)) == std::to_string(11 + k));
        }
    }
    // An error's place is the statement's text's, however often it was seen.
    for (int i = 0; i < 4; i++) {
        auto stmts = db->parse("SELECT nope");
        REQUIRE(stmts);
        auto st = db->prepare((*stmts)[0]);
        REQUIRE(!st);
        CHECK(sqlstate(st.error()) == "42703");
        CHECK(sql_position(st.error()) == 8);
    }
}

// M (docs/sql-plan-cache-design.md): a budget several sessions share.
TEST_CASE("sql plan cache: PC4 and PC5, a budget bounds the sessions' plans and changes no result", "[sql][plan-cache]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(k int PRIMARY KEY, s text); INSERT INTO t VALUES (1, 'a'), (2, 'b'), (3, 'c')");
    auto budget = std::make_shared<PlanBudget>(64 << 10);
    db->set_plan_budget(budget);
    {
        std::vector<Database> sessions;
        for (int i = 0; i < 4; i++) sessions.push_back(db->session());
        std::mt19937 rng(3);
        for (int i = 0; i < 1500; i++) {
            auto& s = sessions[rng() % sessions.size()];
            const int k = int(rng() % 12);
            const std::string want = std::format("{}|x{}\n", 1 + k % 3, k);
            CHECK(run(s, std::format("SELECT k, 'x{}' FROM t WHERE k = {}", k, 1 + k % 3)) == want);
            REQUIRE(budget->used() <= budget->limit());
        }
        CHECK(budget->used() > 0);
        // A text of the session's own makes room for the next.
        warm(sessions[0], "SELECT count(*) FROM t");
        warm(sessions[0], "SELECT max(k) FROM t");
        // Held while its plan is given up: the statement goes on.
        auto st = sessions[1].prepare("SELECT k FROM t ORDER BY k");
        for (int i = 0; i < 3; i++) st = sessions[1].prepare("SELECT k FROM t ORDER BY k");
        REQUIRE(st);
        for (int i = 0; i < 30; i++) {
            for (int j = 0; j < 3; j++) run(sessions[1], std::format("SELECT s, {} FROM t", i));
        }
        auto row = st->step();
        REQUIRE((row && *row));
        CHECK(format(st->column(0)) == "1");
    }
    CHECK(budget->used() == 0);

    // A plan larger than the whole budget costs the session none of its others.
    auto small = db->session();
    small.set_plan_budget(std::make_shared<PlanBudget>(12 << 10));
    warm(small, "SELECT 7");
    std::string big = "SELECT 0";
    for (int i = 0; i < 200; i++) big += std::format(", k + {}", i);
    big += " FROM t";
    for (int i = 0; i < 4; i++) run(small, big);
    const uint64_t lent = small.plans_reused();
    run(small, "SELECT 7");
    CHECK(small.plans_reused() == lent + 1);

    // None kept.
    auto none = db->session();
    none.set_plan_budget(std::make_shared<PlanBudget>(0));
    for (int i = 0; i < 4; i++) CHECK(run(none, "SELECT 7") == "7\n");
    CHECK(none.plans_reused() == 0);
}

TEST_CASE("sql plan cache: PC6, plans unused for a while make room under pressure", "[sql][plan-cache]")
{
    auto db = Database::open();
    REQUIRE(db);
    exec(*db, "CREATE TABLE t(k int PRIMARY KEY, s text); INSERT INTO t VALUES (1, 'a')");
    auto budget = std::make_shared<PlanBudget>(48 << 10);
    budget->tick(100);
    db->set_plan_budget(budget);
    auto a = db->session(), b = db->session();
    for (int i = 0; i < 20; i++) {
        for (int j = 0; j < 3; j++) run(a, std::format("SELECT s, {} FROM t", i));
    }
    const uint64_t full = budget->used();
    CHECK(full > budget->limit() / 2);

    // Not pressed: nothing goes, however old.
    budget->tick(200);
    a.drop_unused_plans();
    CHECK(budget->used() == full);

    // b finds no room and has nothing to give; a's plans are recent, then old.
    run(a, "SELECT s, 19 FROM t");
    for (int i = 0; i < 8; i++) {
        for (int j = 0; j < 3; j++) run(b, std::format("SELECT k, s, {} FROM t WHERE k >= 0 ORDER BY s, k", i));
    }
    CHECK(budget->pressed());
    budget->tick(201);
    a.drop_unused_plans();
    CHECK(budget->used() < full);
    CHECK(budget->used() <= budget->limit() - budget->limit() / 8);
    CHECK_FALSE(budget->pressed());
    warm(b, "SELECT 7");   // an eighth of the budget is free, 6 KB: a small one fits
}
