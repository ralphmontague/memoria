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

// L4's verifier and printer on hand-made documents (docs/sql-l4-design.md, P1): each rule of
// the verifier held by a document that keeps it and broken by one that does not, with its
// message; the printer's text.

#include "../../dsl-engine/sql/lib/core/core.hpp"

#include <memoria/sql/errors.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

using namespace memoria::sql;
namespace l4ir = memoria::sql::ir::l4;
namespace lw = logos::writ;

namespace {

const int64_t I4 = l4::pack(SqlType{TypeId::int4});
const int64_t TX = l4::pack(SqlType{TypeId::text});
const int64_t BO = l4::pack(SqlType{TypeId::boolean});

template <class T> T ok(logos::expected<T> v)
{
    REQUIRE(v);
    return std::move(*v);
}

inline void ok(logos::expected<void> v) { REQUIRE(v); }

// A document and the nodes made in it.
struct Doc {
    lw::WritCtr doc = ok(lw::WritCtr::make(256));

    logos::idl::Seq<int64_t> types(std::vector<int64_t> ts)
    {
        auto s = ok(logos::idl::Seq<int64_t>::make(doc));
        for (auto t: ts) ok(s.push_back(t));
        return s;
    }
    logos::idl::Seq<l4ir::Scalar> scalars(std::vector<l4ir::Scalar> xs)
    {
        auto s = ok(logos::idl::Seq<l4ir::Scalar>::make(doc));
        for (auto& x: xs) ok(s.push_back(x));
        return s;
    }
    logos::idl::Seq<l4ir::Rel> rels(std::vector<l4ir::Rel> xs)
    {
        auto s = ok(logos::idl::Seq<l4ir::Rel>::make(doc));
        for (auto& x: xs) ok(s.push_back(x));
        return s;
    }
    l4ir::Scalar col(uint32_t i, int64_t ty = I4)
    {
        auto c = ok(l4ir::Col::make(doc));
        ok(c.set_ty(ty));
        ok(c.set_i(i));
        return c;
    }
    l4ir::Scalar outer(uint32_t i, int64_t ty = I4, uint8_t depth = 1)
    {
        auto c = ok(l4ir::Outer::make(doc));
        ok(c.set_ty(ty));
        ok(c.set_i(i));
        if (depth != 1) ok(c.set_depth(depth));
        return c;
    }
    l4ir::Scalar param(uint32_t n, int64_t ty = I4)
    {
        auto c = ok(l4ir::Param::make(doc));
        ok(c.set_ty(ty));
        ok(c.set_n(n));
        return c;
    }
    l4ir::Scalar call(uint32_t fn, std::vector<l4ir::Scalar> args, int64_t ty = BO)
    {
        auto c = ok(l4ir::Call::make(doc));
        ok(c.set_ty(ty));
        ok(c.set_func(fn));
        ok(c.set_args(scalars(std::move(args))));
        return c;
    }
    l4ir::Rel table(uint32_t t, std::vector<int64_t> ts)
    {
        auto g = ok(l4ir::Get::make(doc));
        ok(g.set_types(types(std::move(ts))));
        ok(g.set_table(t));
        return g;
    }
    l4ir::Rel work(int32_t id, std::vector<int64_t> ts)
    {
        auto g = ok(l4ir::Get::make(doc));
        ok(g.set_types(types(std::move(ts))));
        ok(g.set_work(id));
        return g;
    }
    l4ir::Rel filter(l4ir::Rel in, l4ir::Scalar pred)
    {
        auto f = ok(l4ir::Filter::make(doc));
        ok(f.set_types(l4_types(in)));
        ok(f.set_input(in));
        ok(f.set_pred(pred));
        return f;
    }
    l4ir::Rel map(l4ir::Rel in, std::vector<l4ir::Scalar> xs)
    {
        auto m = ok(l4ir::Map::make(doc));
        std::vector<int64_t> ts;
        for (auto& x: xs) ts.push_back(l4::type_of(x.idl_borrow()));
        ok(m.set_types(types(ts)));
        ok(m.set_input(in));
        ok(m.set_scalars(scalars(std::move(xs))));
        return m;
    }
    l4ir::Rel join(uint8_t kind, std::vector<l4ir::Rel> ins, std::optional<l4ir::Scalar> pred = {})
    {
        auto j = ok(l4ir::Join::make(doc));
        std::vector<int64_t> ts;
        for (auto& in: ins) {
            auto t = in.idl_borrow();
            auto c = l4_types(in);
            for (size_t i = 0; i < c.size(); i++) ts.push_back(c[i]);
            (void)t;
        }
        ok(j.set_types(types(ts)));
        ok(j.set_inputs(rels(std::move(ins))));
        ok(j.set_kind(kind));
        if (pred) ok(j.set_pred(*pred));
        return j;
    }
    l4ir::Rel apply(l4ir::Rel in, l4ir::Rel inner, uint8_t kind = 0)
    {
        auto a = ok(l4ir::Apply::make(doc));
        std::vector<int64_t> ts;
        for (auto r: {in, inner}) {
            auto c = l4_types(r);
            for (size_t i = 0; i < c.size(); i++) ts.push_back(c[i]);
        }
        ok(a.set_types(types(ts)));
        ok(a.set_input(in));
        ok(a.set_inner(inner));
        ok(a.set_kind(kind));
        return a;
    }
    l4ir::Rel letrec(int32_t id, uint8_t merge, l4ir::Rel init, l4ir::Rel step)
    {
        auto b = ok(l4ir::Binding::make(doc));
        ok(b.set_work(id));
        ok(b.set_merge(merge));
        ok(b.set_init(init));
        ok(b.set_step(step));
        auto bs = ok(logos::idl::Seq<l4ir::Binding>::make(doc));
        ok(bs.push_back(b));
        auto l = ok(l4ir::LetRec::make(doc));
        ok(l.set_types(l4_types(init)));
        ok(l.set_bindings(bs));
        return l;
    }
    // Bindings without a step, 5, 6 .., and what reads them.
    l4ir::Rel let(std::vector<l4ir::Rel> rows, std::optional<l4ir::Rel> body)
    {
        auto bs = ok(logos::idl::Seq<l4ir::Binding>::make(doc));
        for (size_t i = 0; i < rows.size(); i++) {
            auto b = ok(l4ir::Binding::make(doc));
            ok(b.set_work(int32_t(5 + i)));
            ok(b.set_merge(1));
            ok(b.set_init(rows[i]));
            ok(b.set_name(i ? "r" : "q"));
            ok(bs.push_back(b));
        }
        auto l = ok(l4ir::LetRec::make(doc));
        ok(l.set_types(l4_types(body ? *body : rows[0])));
        ok(l.set_bindings(bs));
        if (body) ok(l.set_body(*body));
        return l;
    }
    // The relation 5, a group of its own: `whole`, and a choice by the columns of its keys, each key's ended by -1.
    l4ir::Rel once(l4ir::Rel init, bool whole, std::optional<std::vector<int32_t>> choice, std::optional<l4ir::Rel> step = {})
    {
        auto b = ok(l4ir::Binding::make(doc));
        ok(b.set_work(5));
        ok(b.set_merge(0));
        ok(b.set_init(init));
        ok(b.set_group(1));
        if (whole) ok(b.set_whole(1));
        if (step) ok(b.set_step(*step));
        if (choice) {
            auto cs = ok(logos::idl::Seq<int32_t>::make(doc));
            for (const int32_t c: *choice) ok(cs.push_back(c));
            ok(b.set_choice(cs));
        }
        auto bs = ok(logos::idl::Seq<l4ir::Binding>::make(doc));
        ok(bs.push_back(b));
        auto l = ok(l4ir::LetRec::make(doc));
        ok(l.set_types(l4_types(init)));
        ok(l.set_bindings(bs));
        ok(l.set_body(work(5, {I4, I4})));
        return l;
    }
    static logos::idl::Seq<int64_t> l4_types(const l4ir::Rel& r)
    {
        return r.visit([](const auto& n) { return n.types(); });
    }
};

std::string error_of(const memoria::Expected<void>& r)
{
    REQUIRE(!r);
    return sql_message(r.error());
}

}   // namespace

TEST_CASE("sql l4: a type packed in a document reads back as itself", "[sql][l4]")
{
    for (SqlType t: {SqlType{TypeId::int4}, SqlType{TypeId::varchar, 10}, SqlType::array_of(SqlType{TypeId::numeric, (12 << 16) | 2}),
                     SqlType{TypeId::text}}) {
        t.coll = 7;
        const SqlType b = l4::unpack(l4::pack(t));
        CHECK(b.id == t.id);
        CHECK(b.elem == t.elem);
        CHECK(b.mod == t.mod);
        CHECK(b.coll == t.coll);
        CHECK(l4::identity(l4::pack(t)) == l4::identity(l4::pack(SqlType{t.id, t.mod, t.elem})));
    }
}

TEST_CASE("sql l4: a well-formed document verifies, and prints as a tree", "[sql][l4]")
{
    Doc d;
    // SELECT a + 1 FROM t JOIN u ON t.a = u.b WHERE t.c = $1
    auto t = d.table(0, {I4, TX});
    auto u = d.table(1, {I4});
    auto j = d.join(0, {t, u}, d.call(8, {d.col(0), d.col(2)}));
    auto f = d.filter(j, d.call(8, {d.col(1, TX), d.param(0, TX)}));
    auto m = d.map(f, {d.call(0, {d.col(0), d.col(2)}, I4)});
    CHECK(l4::verify(m.idl_borrow()));
    l4::Names n;
    n.table = [](uint32_t i) { return std::string(i ? "u" : "t"); };
    n.type = [](SqlType s) { return std::string(s.id == TypeId::int4 ? "int4" : s.id == TypeId::text ? "text" : "bool"); };
    CHECK(l4::print(m.idl_borrow(), n) ==
          "Map fn0(#0, #2) -> (int4)\n"
          "  Filter fn8(#1, $1) -> (int4, text, int4)\n"
          "    Join inner on fn8(#0, #2) -> (int4, text, int4)\n"
          "      Get t -> (int4, text)\n"
          "      Get u -> (int4)\n");
}

TEST_CASE("sql l4: a node two parents name is one node, printed once", "[sql][l4]")
{
    Doc d;
    auto t = d.table(0, {I4});
    auto j = d.join(1, {t, t});
    CHECK(l4::verify(j.idl_borrow()));
    l4::Names n;
    n.type = [](SqlType) { return std::string("int4"); };
    CHECK(l4::print(j.idl_borrow(), n) ==
          "Join cross -> (int4, int4)\n"
          "  #1=Get t0 -> (int4)\n"
          "  #1\n");
}

TEST_CASE("sql l4: the verifier's rules, each with its message", "[sql][l4]")
{
    SECTION("a Col within its row")
    {
        Doc d;
        auto f = d.filter(d.table(0, {I4}), d.call(8, {d.col(0), d.col(1)}));
        CHECK(error_of(l4::verify(f.idl_borrow())) == "L4: Col(1) of a row of 1 columns (at Filter.pred.args[1])");
    }
    SECTION("a join's columns are its inputs' side by side")
    {
        Doc d;
        auto j = d.join(0, {d.table(0, {I4}), d.table(1, {TX})}, d.call(8, {d.col(0), d.col(1, TX)}));
        CHECK(l4::verify(j.idl_borrow()));
        auto bad = d.join(0, {d.table(0, {I4}), d.table(1, {TX})}, d.call(8, {d.col(0), d.col(2)}));
        CHECK(error_of(l4::verify(bad.idl_borrow())) == "L4: Col(2) of a row of 2 columns (at Join.pred.args[1])");
    }
    SECTION("an outer join of two inputs")
    {
        Doc d;
        auto t = d.table(0, {I4});
        auto j = d.join(2, {t, t, t});
        CHECK(error_of(l4::verify(j.idl_borrow())) == "L4: a join of kind 2 of 3 inputs (at Join)");
    }
    SECTION("a relation keeps its input's types")
    {
        Doc d;
        auto in = d.table(0, {I4});
        auto f = ok(l4ir::Filter::make(d.doc));
        ok(f.set_types(d.types({TX})));
        ok(f.set_input(in));
        ok(f.set_pred(d.call(8, {d.col(0), d.col(0)})));
        const std::string e = error_of(l4::verify(l4ir::Rel(f).idl_borrow()));
        CHECK(e.starts_with("L4: column 0 of type "));
        CHECK(e.ends_with("(at Filter)"));
    }
    SECTION("names as many as the columns")
    {
        Doc d;
        auto g = ok(l4ir::Get::make(d.doc));
        ok(g.set_types(d.types({I4, I4})));
        ok(g.set_table(0));
        auto ns = ok(logos::idl::Seq<std::string_view>::make(d.doc));
        ok(ns.push_back("a"));
        ok(g.set_names(ns));
        CHECK(error_of(l4::verify(l4ir::Rel(g).idl_borrow())) == "L4: 1 names of 2 columns (at Get)");
    }
    SECTION("a Get of one source")
    {
        Doc d;
        auto g = ok(l4ir::Get::make(d.doc));
        ok(g.set_types(d.types({I4})));
        CHECK(error_of(l4::verify(l4ir::Rel(g).idl_borrow())) == "L4: a Get of 0 sources (at Get)");
    }
    SECTION("an Outer within an Apply's frame")
    {
        Doc d;
        auto t = d.table(0, {I4, I4});
        auto inner = d.filter(d.table(1, {I4}), d.call(8, {d.col(0), d.outer(1)}));
        CHECK(l4::verify(d.apply(t, inner).idl_borrow()));
        auto bad = d.filter(d.table(1, {I4}), d.call(8, {d.col(0), d.outer(2)}));
        CHECK(error_of(l4::verify(d.apply(t, bad).idl_borrow())) == "L4: Outer(2) of a frame of 2 columns (at Apply.inner:Filter.pred.args[1])");
        CHECK(error_of(l4::verify(bad.idl_borrow())) == "L4: Outer at depth 1 with 0 correlation frames (at Filter.pred.args[1])");
    }
    SECTION("an Apply by groups: the values of each, and the inner's columns")
    {
        Doc d;
        const auto one = [&](std::vector<l4ir::Scalar> vals, l4ir::Rel groups, std::vector<l4ir::Scalar> none, uint8_t kind = 0) {
            auto a = ok(l4ir::Apply::make(d.doc));
            if (kind != 5) ok(a.set_types(d.types({I4})));
            else ok(a.set_types(d.types({})));
            ok(a.set_inner(d.filter(d.table(1, {I4}), d.call(8, {d.col(0), d.outer(0)}))));
            ok(a.set_corr(d.scalars({d.col(1)})));
            ok(a.set_kind(kind));
            ok(a.set_groups(groups));
            if (!vals.empty()) ok(a.set_vals(d.scalars(std::move(vals))));
            if (!none.empty()) ok(a.set_none(d.scalars(std::move(none))));
            auto j = ok(l4ir::Join::make(d.doc));
            ok(j.set_types(d.types(kind == 5 ? std::vector<int64_t>{I4, I4} : std::vector<int64_t>{I4, I4, I4})));
            ok(j.set_inputs(d.rels({d.table(0, {I4, I4}), a})));
            ok(j.set_kind(0));
            ok(j.set_unplanned(1));
            return l4ir::Rel(j);
        };
        const auto good = one({d.col(1)}, d.table(2, {I4, I4}), {d.param(1)});
        REQUIRE(l4::verify(good.idl_borrow()));
        CHECK(l4::print(good.idl_borrow()).find("or groups by #1") != std::string::npos);
        const auto refused = [&](const l4ir::Rel& r, std::string_view why) {
            const std::string e = error_of(l4::verify(r.idl_borrow()));
            INFO(e);
            CHECK(e.find(why) != std::string::npos);
        };
        refused(one({d.col(1)}, d.table(2, {I4}), {d.param(1)}), "groups of 1 columns by 1 values, and 1 without a group, for 1 columns");
        refused(one({d.col(1)}, d.table(2, {I4, I4}), {d.param(1), d.param(1)}), "groups of 2 columns by 1 values, and 2 without a group, for 1 columns");
        refused(one({}, d.table(2, {I4, I4}), {d.param(1)}), "without their values");
        refused(one({d.col(1)}, d.table(2, {I4, I4}), {}), "without their values");
        refused(one({d.col(1)}, d.table(2, {I4, I4}), {d.param(1)}, 5), "groups of an Apply that is no LATERAL input");
        refused(one({d.col(3)}, d.table(2, {I4, I4}), {d.param(1)}), ".vals");
        refused(one({d.col(1)}, d.table(2, {I4, I4}), {d.col(0)}), ".none");
        refused(one({d.col(1)}, d.filter(d.table(2, {I4, I4}), d.call(8, {d.col(0), d.outer(0)})), {d.param(1)}), "groups");
    }
    SECTION("a Sub's relation in its own frame")
    {
        Doc d;
        auto inner = d.filter(d.table(1, {I4}), d.call(8, {d.col(0), d.outer(0)}));
        auto s = ok(l4ir::Sub::make(d.doc));
        ok(s.set_ty(BO));
        ok(s.set_op(1));
        ok(s.set_rel(inner));
        auto f = d.filter(d.table(0, {I4}), l4ir::Scalar(s));
        CHECK(l4::verify(f.idl_borrow()));
        l4::Names n;
        n.type = [](SqlType) { return std::string("int4"); };
        CHECK(l4::print(f.idl_borrow(), n) ==
              "Filter EXISTS(@1) -> (int4)\n"
              "  @1: Filter fn8(#0, ^0) -> (int4)\n"
              "    Get t1 -> (int4)\n"
              "  Get t0 -> (int4)\n");
    }
    SECTION("a LetRec's binding read in its step, its merge set or bag")
    {
        Doc d;
        auto init = d.table(0, {I4});
        auto step = d.filter(d.work(5, {I4}), d.call(8, {d.col(0), d.col(0)}));
        CHECK(l4::verify(d.letrec(5, 0, init, step).idl_borrow()));
        CHECK(error_of(l4::verify(step.idl_borrow())) == "L4: Get of binding 5, not in scope (at Filter.input:Get)");
        CHECK(error_of(l4::verify(d.letrec(5, 2, init, step).idl_borrow())) ==
              "L4: a binding of merge lattice (not supported: A8) (at LetRec.bindings[0])");
        auto wide = d.filter(d.work(5, {I4, I4}), d.call(8, {d.col(0), d.col(0)}));
        CHECK(error_of(l4::verify(d.letrec(5, 0, init, wide).idl_borrow())) ==
              "L4: Get of binding 5 of 1 columns, 2 read (at LetRec.bindings[0].step:Filter.input:Get)");
    }
    SECTION("a binding without a step is read by those after it and by the body")
    {
        Doc d;
        auto t = d.table(0, {I4});
        auto five = d.work(5, {I4}), six = d.work(6, {I4});
        auto l = d.let({t, d.join(0, {five, five})}, d.join(0, {five, d.work(6, {I4, I4})}));
        CHECK(l4::verify(l.idl_borrow()));
        CHECK(l4::print(l.idl_borrow()) ==
              "LetRec 5 q bag, 6 r bag -> (integer, integer, integer)\n"
              "  5 init: Get t0 -> (integer)\n"
              "  6 init: Join inner -> (integer, integer)\n"
              "    #1=Get work 5 -> (integer)\n"
              "    #1\n"
              "  body: Join inner -> (integer, integer, integer)\n"
              "    #1\n"
              "    Get work 6 -> (integer, integer)\n");
        CHECK(error_of(l4::verify(d.let({five, t}, five).idl_borrow())) == "L4: Get of binding 5, not in scope (at LetRec.bindings[0].init:Get)");
        CHECK(error_of(l4::verify(d.let({six, t}, five).idl_borrow())) == "L4: Get of binding 6, not in scope (at LetRec.bindings[0].init:Get)");
        CHECK(error_of(l4::verify(d.let({t}, {}).idl_borrow())) == "L4: a binding without a step, and no body (at LetRec.bindings[0])");
    }
    SECTION("a relation that is computed once, and a choice by its keys")
    {
        Doc d;
        auto t = d.table(0, {I4, I4});
        auto step = d.filter(d.work(5, {I4, I4}), d.call(8, {d.col(0), d.col(1)}));
        auto l = d.once(t, true, {{1, -1, 0, 1, -1}});
        CHECK(l4::verify(l.idl_borrow()));
        CHECK(l4::print(l.idl_borrow()) ==
              "LetRec 5 set of group 1 whole key 1; key 0,1; -> (integer, integer)\n"
              "  5 init: Get t0 -> (integer, integer)\n"
              "  body: Get work 5 -> (integer, integer)\n");
        CHECK(l4::verify(d.once(t, true, {}).idl_borrow()));
        CHECK(l4::verify(d.once(t, false, {}, step).idl_borrow()));
        CHECK(error_of(l4::verify(d.once(t, false, {}).idl_borrow())) == "L4: a binding of a group without a step, or without a body to read it (at LetRec.bindings[0])");
        const auto refused = [&](bool whole, std::vector<int32_t> choice) { return error_of(l4::verify(d.once(t, whole, choice, step).idl_borrow())); };
        const std::string no_keys = "L4: a binding's choice without its keys (at LetRec.bindings[0])";
        CHECK(refused(false, {0, -1}) == no_keys);
        CHECK(refused(true, {}) == no_keys);
        CHECK(refused(true, {0, 1}) == no_keys);
        CHECK(refused(true, {-2, -1}) == "L4: a binding's choice by column -2 (at LetRec.bindings[0])");
        CHECK(refused(true, {2, -1}) == "L4: a binding's choice by column 2 (at LetRec.bindings[0])");
    }
    SECTION("a statement's snapshot is read without a binding")
    {
        Doc d;
        CHECK(l4::verify(d.work(-1000000, {I4}).idl_borrow()));
    }
    SECTION("no cycle")
    {
        Doc d;
        auto in = d.table(0, {I4});
        auto f = ok(l4ir::Filter::make(d.doc));
        ok(f.set_types(d.types({I4})));
        ok(f.set_input(in));
        ok(f.set_pred(d.call(8, {d.col(0), d.col(0)})));
        auto g = ok(l4ir::Filter::make(d.doc));
        ok(g.set_types(d.types({I4})));
        ok(g.set_input(l4ir::Rel(f)));
        ok(g.set_pred(d.call(8, {d.col(0), d.col(0)})));
        ok(f.set_input(l4ir::Rel(g)));   // f -> g -> f
        CHECK(error_of(l4::verify(l4ir::Rel(f).idl_borrow())) == "L4: a cycle (at Filter.input:Filter.input)");
    }
    SECTION("a Result's keys over its body's columns")
    {
        Doc d;
        auto body = d.table(0, {I4});
        auto r = ok(l4ir::Result::make(d.doc));
        ok(r.set_body(body));
        ok(r.set_keys(d.scalars({d.col(0)})));
        CHECK(l4::verify(r.idl_borrow()));
        ok(r.set_keys(d.scalars({d.col(1)})));
        CHECK(error_of(l4::verify(r.idl_borrow())) == "L4: Col(1) of a row of 1 columns (at keys[0])");
        ok(r.set_keys(d.scalars({d.col(0)})));
        auto desc = std::vector<uint8_t>{1, 0};
        ok(r.set_desc(std::span<const uint8_t>(desc)));
        CHECK(error_of(l4::verify(r.idl_borrow())) == "L4: 2 flags for 1 keys (at desc)");
    }
}
