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
        const std::pair<uint64_t, uint64_t> at[] = {{0, places[4999]}, {0, places[3]}, {0, places[300]}};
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
        CHECK((of(keyed)->indexed && !of(keyed)->too_large && of(keyed)->at.size() == 900));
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
    CHECK((of(again)->rows && !of(again)->indexed));

    // An index larger than work_mem is none: all rows, and the filter above chooses.
    s.ctx.work_mem = 899 * 16;
    s.outer = number(4);
    for (const int64_t more: {0, 16}) {
        s.ctx.work_mem += more;
        const auto keyed = kept(in, false, by_outer());
        plans.push_back(keyed);
        s.run(*keyed);
        CHECK(s.run(*keyed).size() == (more ? 100 : 1000));
        CHECK(of(keyed)->too_large == !more);
        CHECK(of(keyed)->at.size() == (more ? 900 : 0));
    }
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
    CHECK(builds("SELECT * FROM (DATALOG $$r(a, n) :- t(a: a), n = sum y : { q(a, y), y < 100 }. q(x, y) :- e(a: x, b: z), e(a: z, b: y), y < 2000.$$) p") == std::vector{true});
    CHECK(builds("SELECT t.a, z.n FROM t, LATERAL (SELECT count(*) AS n FROM e, (SELECT DISTINCT a, b FROM e) d WHERE e.a = t.b AND d.a = e.b) z") == std::vector{true});
    CHECK(builds("SELECT t.a, z.n FROM t, LATERAL (SELECT count(*) AS n FROM e, (SELECT DISTINCT a, b FROM e) d WHERE e.a = t.b AND d.a + t.a = e.b) z") == std::vector{false});
}
