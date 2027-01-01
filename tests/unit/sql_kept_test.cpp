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

// The rows that a statement keeps to read again (lib/exec/kept.hpp; docs/query-core-design.md, QC2b): what is kept, when, and how
// it is found. What queries give by it is sql_program_query_test.cpp's.

#include "../../dsl-engine/sql/lib/session/internal.hpp"
#include "../../dsl-engine/sql/lib/exec/kept.hpp"

#include <memoria/sql/database.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <map>
#include <random>
#include <vector>

using namespace memoria;
using namespace memoria::sql;

namespace {

const SqlType Int{TypeId::int8};

Value number(int64_t v) { return Value::of_int(TypeId::int8, v); }
Value none()
{
    Value v = number(0);
    v.null = true;
    return v;
}

BExprP node(BK kind, int index, Value v = {})
{
    auto e = std::make_shared<BExpr>();
    e->kind = kind;
    e->type = Int;
    e->index = index;
    e->val = v;
    return e;
}

// Rows (i % 10, i), where i % 10 is 9 the first column is NULL.
PlanP values(int n)
{
    auto p = std::make_shared<Plan>();
    p->kind = PK::values;
    p->types = {Int, Int};
    p->names = {"k", "i"};
    for (int i = 0; i < n; i++) p->rows.push_back({node(BK::constant, 0, i % 10 == 9 ? none() : number(i % 10)), node(BK::constant, 0, number(i))});
    return p;
}

PlanP kept(PlanP in, bool all, std::shared_ptr<const KeyedRead> keyed = {})
{
    auto p = std::make_shared<Plan>();
    p->kind = PK::kept;
    p->types = in->types;
    p->names = in->names;
    p->all = all;
    p->keyed = std::move(keyed);
    p->inputs = {std::move(in)};
    return p;
}

struct Statement_ {
    Database db = *Database::open();
    TextPool pool;
    std::vector<Value> params;
    Ctx ctx{DatabaseAccess::engine(db).st.get(), pool, params, {}, {}, {}};
    Value outer = number(0);

    Statement_() { ctx.corr.push_back(&outer); }

    std::vector<int64_t> run(const Plan& p, size_t most = SIZE_MAX)
    {
        std::vector<int64_t> r;
        const auto more = sql::run(p, ctx, [&](RowRef row) -> Expected<bool> {
            r.push_back(row[1].i);
            return r.size() < most;
        });
        REQUIRE(more);
        CHECK(*more == (r.size() < most));
        return r;
    }
};

std::shared_ptr<const KeyedRead> by_outer()
{
    auto k = std::make_shared<KeyedRead>();
    k->keys = {node(BK::column, 0)};
    k->vals = {node(BK::outer, 0)};
    return k;
}

}

TEST_CASE("kept rows: in memory, in a spill, and no further than they are wanted", "[sql][kept]")
{
    Statement_ s;
    for (const bool spill: {false, true}) {
        s.ctx.work_mem = spill ? 16 * 1024 : 0;
        KeptRows rows(std::vector<SqlType>{Int, {TypeId::text}});
        CHECK(rows.empty());
        for (int i = 0; i < 5000; i++) {
            const Value v[] = {number(i), Value::of_text(TypeId::text, s.pool.keep(std::string(size_t(i % 13), 'x')))};
            REQUIRE(rows.append(v, s.ctx));
        }
        CHECK_FALSE(rows.empty());
        CHECK((rows.work_table().spill != nullptr) == spill);
        std::vector<uint64_t> places;
        const auto all = rows.each(s.ctx, [&](uint64_t at, RowRef r) -> Expected<bool> {
            CHECK((r[0].i == int64_t(places.size()) && r[1].s.size() == places.size() % 13));
            places.push_back(at);
            return true;
        });
        CHECK((all && *all));
        REQUIRE(places.size() == 5000);
        int n = 0;
        const auto some = rows.each(s.ctx, [&](uint64_t, RowRef) -> Expected<bool> { return ++n < 7; });
        CHECK((some && !*some && n == 7));
        const uint64_t at[] = {places[4999], places[3], places[300]};
        std::vector<int64_t> got;
        const auto given = rows.give_at(at, s.ctx, [&](RowRef r) -> Expected<bool> {
            got.push_back(r[0].i);
            return got.size() < 2;
        });
        CHECK((given && !*given));
        CHECK(got == std::vector<int64_t>{4999, 3});
    }
}

TEST_CASE("kept rows: for whom and from when", "[sql][kept]")
{
    Statement_ s;
    s.ctx.work_mem = 4 << 20;
    const PlanP in = values(1000);
    const auto of = [&](const PlanP& p) { return s.ctx.kept.at(p.get()); };
    std::vector<PlanP> plans;                       // they live as long as the statement, which knows them by their places

    // One reader takes the rows as they come.
    const auto one = kept(in, false);
    CHECK(s.run(*one).size() == 1000);
    CHECK(s.ctx.kept.empty());

    // Several: once.
    const auto shared = kept(in, true);
    CHECK(s.run(*shared).size() == 1000);
    const auto rows = of(shared)->rows;
    REQUIRE(rows);
    CHECK(s.run(*shared, 3) == std::vector<int64_t>{0, 1, 2});
    CHECK(of(shared)->rows == rows);

    // In a frame: from the second run on, an index without the NULLs; the rows that others keep are not kept again.
    for (const bool over: {false, true}) {
        const auto keyed = kept(over ? shared : in, false, by_outer());
        plans.push_back(keyed);
        s.outer = number(4);
        CHECK(s.run(*keyed).size() == 1000);
        CHECK_FALSE(of(keyed)->rows);
        const auto found = s.run(*keyed);
        CHECK(found.size() == 100);
        CHECK((found.front() == 4 && found[1] == 14 && found.back() == 994));
        CHECK((of(keyed)->rows == rows) == over);
        CHECK((of(keyed)->at && !of(keyed)->at->spilled()));
        s.outer = none();
        CHECK(s.run(*keyed).empty());
        s.outer = number(77);
        CHECK(s.run(*keyed).empty());
        s.outer = number(5);
        CHECK(s.run(*keyed, 2) == std::vector<int64_t>{5, 15});
    }

    // Without a key there is no index.
    const auto again = kept(in, false, std::make_shared<KeyedRead>());
    CHECK(s.run(*again).size() == 1000);
    CHECK_FALSE(of(again)->rows);
    CHECK(s.run(*again).size() == 1000);
    CHECK((of(again)->rows && !of(again)->at));

    // An index larger than work_mem is in a spill, and finds the same.
    s.ctx.work_mem = 899 * 16;
    s.outer = number(4);
    for (const int64_t more: {0, 16}) {
        s.ctx.work_mem += more;
        const auto keyed = kept(in, false, by_outer());
        plans.push_back(keyed);
        s.run(*keyed);
        const auto found = s.run(*keyed);
        CHECK(found.size() == 100);
        CHECK((found.front() == 4 && found[1] == 14 && found.back() == 994));
        CHECK(of(keyed)->at->spilled() == !more);
        // It is made once: what stands there is what the next run asks.
        of(keyed)->at = Places{};
        CHECK(s.run(*keyed).empty());
    }
}

TEST_CASE("kept rows: places by their hashes, past memory too", "[sql][kept]")
{
    Statement_ s;
    std::mt19937_64 rnd(20270101);
    for (const int n: {0, 1, 2, 127, 128, 129, 255, 1000, 5000}) {
        for (const int64_t most: {0, 16, 48, 128 * 16, 1000 * 16}) {
            if (most && n * 16 / most > 400) continue;
            for (const uint64_t hashes: {uint64_t(1), uint64_t(7), uint64_t(900), UINT64_MAX}) {
                INFO(n << " " << most << " " << hashes);
                s.ctx.work_mem = most;
                Places at;
                at.expect(uint64_t(n / 2), s.ctx);
                std::multimap<uint64_t, uint64_t> is;
                for (int i = 0; i < n; i++) {
                    const uint64_t h = rnd() % hashes * (UINT64_MAX / hashes);
                    REQUIRE(at.add(h, uint64_t(i), s.ctx));
                    is.emplace(h, uint64_t(i));
                }
                REQUIRE(at.made(s.ctx));
                CHECK(at.spilled() == (most && n * 16 > most));
                bool same = true;
                const auto check = [&](uint64_t h) {
                    std::vector<uint64_t> found{77}, want{77};
                    REQUIRE(at.find(h, found));
                    for (auto [i, end] = is.equal_range(h); i != end; ++i) want.push_back(i->second);
                    same = same && found == want;
                };
                for (int i = 0; i < 300; i++) check(rnd() % hashes * (UINT64_MAX / hashes));
                size_t k = 0;
                for (const auto& x: is) {
                    if (k++ % 7 == 0) check(x.first);
                }
                for (const uint64_t h: {uint64_t(0), uint64_t(5), UINT64_MAX}) check(h);
                CHECK(same);
            }
        }
    }
}

// A search reads to the last of its hash, not to the end.
TEST_CASE("kept rows: a place is found by few reads", "[sql][kept]")
{
    Statement_ s;
    s.ctx.work_mem = 64 * 1024;
    Places at;
    const uint64_t n = 400000;
    for (uint64_t i = 0; i < n; i++) REQUIRE(at.add(i * 2654435761 % n, i, s.ctx));
    REQUIRE(at.made(s.ctx));
    REQUIRE(at.spilled());
    const auto time = [&](uint64_t from) {
        const auto start = std::chrono::steady_clock::now();
        std::vector<uint64_t> found;
        for (uint64_t h = from; h < from + 400; h++) REQUIRE(at.find(h, found));
        CHECK(found.size() == 400);
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    };
    const double first = std::min(time(0), time(500)), last = std::min(time(n - 400), time(n - 900));
    INFO(first << " " << last);
    CHECK(first < last * 30);
}

// Each node read by two others: as many ways as no walk could go.
TEST_CASE("kept rows: who walks a plan meets a relation once", "[sql][kept]")
{
    PlanP p = values(2);
    for (int i = 0; i < 60; i++) {
        auto j = std::make_shared<Plan>();
        j->kind = PK::setop;
        j->all = true;
        j->types = p->types;
        j->names = p->names;
        j->in = j->in2 = kept(p, true);
        p = std::move(j);
    }
    jit_compile(*p);
    CHECK(explain(*p).size() == 60 * 3 + 1);
    CHECK(session_impl::scanned(*p) == 0);
}

// A join run for each row of a frame makes the table of its side that stays the same once: whatever this side is made of.
TEST_CASE("kept rows: the hash table above them is kept too", "[sql][kept]")
{
    auto db = *Database::open();
    REQUIRE(db.exec("CREATE TABLE t(a int PRIMARY KEY, b int NOT NULL); CREATE TABLE e(a int NOT NULL, b int NOT NULL)"));
    const auto builds = [&](const std::string& q) {
        const auto st = db.prepare(q);
        REQUIRE(st);
        std::vector<bool> r;
        const std::function<void(const Plan&)> walk = [&](const Plan& p) {
            if (p.kind == PK::join) r.push_back(p.keep_build);
            for (const auto& x: p.get_inputs()) walk(*x);
        };
        const std::string is = [&] {
            std::string s;
            for (const auto& l: explain(DatabaseAccess::plan(*st))) s += l + "\n";
            return s;
        }();
        INFO(is);
        CHECK(is.contains("Kept Rows\n"));
        walk(DatabaseAccess::plan(*st));
        return r;
    };
    CHECK(builds("SELECT * FROM (DATALOG $$r(a, n) :- t(a: a), n = sum y : { q(x, y), x < a, y < 100 }. q(x, y) :- e(a: x, b: z), e(a: z, b: y), y < 2000.$$) p") == std::vector{true});
    CHECK(builds("SELECT t.a, z.n FROM t, LATERAL (SELECT count(*) AS n FROM e, (SELECT DISTINCT a, b FROM e) d WHERE e.a = t.b AND d.a = e.b) z") == std::vector{true});
    // Of an aggregate's groups too.
    REQUIRE(db.exec("CREATE VIEW counts AS DATALOG $$r(a, n) :- t(a: a), n = count : { e(a: a) }.$$; CREATE VIEW twice AS SELECT DISTINCT * FROM e"));
    CHECK(builds("SELECT t.a, z.n FROM t, LATERAL (SELECT sum(c.n) AS n FROM counts c, (SELECT * FROM twice OFFSET 0) w WHERE w.b < t.b AND c.a < 9) z") == std::vector{true, true});
    CHECK(builds("SELECT t.a, z.n FROM t, LATERAL (SELECT count(*) AS n FROM e, (SELECT DISTINCT a, b FROM e) d WHERE e.a = t.b AND d.a + t.a = e.b) z") == std::vector{false});
}
