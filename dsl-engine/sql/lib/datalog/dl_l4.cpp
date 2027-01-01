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

// A Datalog rule as L4 (docs/sql-l4-design.md, L5, P6).
//
// The body's row: each positive atom's columns, in the body's order, then the columns its
// assignments, ranges and aggregates compute. A variable's value is its first atom
// column (its "home"); another occurrence in an atom is a predicate `Col = Col` (Datalog's
// =), which the planner reads as one variable. A variable no atom binds is bound by an
// assignment `X = e` (an `Apply` over a `Map`), `X = range(...)` (over a `FlatMap`) or an
// aggregate (over a `Reduce` of its own body, its outer variables its frame), found here
// in the order Datalog's evaluation would bind them.

#include "dl_l4.hpp"

#include "../core/core.hpp"

#include <logos/idl/runtime.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <map>
#include <set>

namespace memoria::sql {

using namespace memoria::ee;
namespace lw = logos::writ;
namespace l4ir = ::memoria::sql::ir::l4;
using logos::idl::Seq;
using ::memoria::sql::type_of;

namespace {

// The variables an expression needs bound: an aggregate's outer ones.
void needed(const ExprPtr& e, std::set<int>& r);

void needed_body(const std::vector<Literal>& body, std::set<int>& r)
{
    for (const auto& l: body) {
        if (l.kind == LitKind::constraint) {
            needed(l.cond, r);
        }
        else {
            for (const auto& a: l.atom.args) needed(a, r);
        }
    }
}

void needed(const ExprPtr& e, std::set<int>& r)
{
    if (!e) return;
    switch (e->op) {
        case ExprOp::var: r.insert(e->var); break;
        case ExprOp::aggregate: {
            std::set<int> inner;
            for (const auto& a: e->args) needed(a, inner);
            needed_body(e->body, inner);
            for (int l: e->locals) inner.erase(l);
            r.insert(inner.begin(), inner.end());
            break;
        }
        default:
            for (const auto& a: e->args) needed(a, r);
    }
}

const std::map<std::string, DlFn, std::less<>>& dl_functors()
{
    static const std::map<std::string, DlFn, std::less<>> m{
        {"=", DlFn::eq}, {"!=", DlFn::ne}, {"<", DlFn::lt}, {"<=", DlFn::le}, {">", DlFn::gt}, {">=", DlFn::ge},
        {"+", DlFn::add}, {"-", DlFn::sub}, {"*", DlFn::mul}, {"/", DlFn::div}, {"%", DlFn::mod}, {"^", DlFn::pow},
        {"min", DlFn::min}, {"max", DlFn::max}, {"neg", DlFn::neg},
        {"band", DlFn::band}, {"bor", DlFn::bor}, {"bxor", DlFn::bxor}, {"bshl", DlFn::bshl}, {"bshr", DlFn::bshr},
        {"bshru", DlFn::bshru}, {"bnot", DlFn::bnot},
        {"land", DlFn::land}, {"lor", DlFn::lor}, {"lxor", DlFn::lxor}, {"lnot", DlFn::lnot},
        {"cat", DlFn::cat}, {"strlen", DlFn::strlen}, {"substr", DlFn::substr}, {"ord", DlFn::ord},
        {"to_number", DlFn::to_number}, {"to_string", DlFn::to_string}, {"to_unsigned", DlFn::to_unsigned},
        {"to_float", DlFn::to_float}, {"match", DlFn::match}, {"contains", DlFn::contains},
        {"true", DlFn::true_}, {"false", DlFn::false_}, {"not", DlFn::not_}, {"autoinc", DlFn::autoinc},
        {"@pack", DlFn::pack}, {"@rf", DlFn::rec_field}, {"bits", DlFn::bits}, {"lot", DlFn::lot},
        {"path", DlFn::path}, {"steps", DlFn::steps}, {"len", DlFn::len}, {"up", DlFn::up}, {"common", DlFn::common},
    };
    return m;
}

// A rule's L4: its writer. An error is the first one (Datalog's message).
class RuleWriter {
public:
    RuleWriter(const Program& prog, TextPool& consts, DlState& dl, RowEnv& env, lw::WritCtr& doc)
        : prog_(prog), consts_(consts), dl_(dl), env_(env), doc_(doc)
    {}

    std::string error;

    Expected<void> rule(const Rule& r)
    {
        Block b;
        LOGOS_TRY(const bool ok, body(r.body, b));
        if (!ok) return {};
        cur_lit_ = int(r.body.size());
        std::vector<Ex> head;
        for (const auto& x: r.head.args) head.push_back(expr(x, b));
        if (!error.empty()) return {};
        LOGOS_TRY(auto join, block(b));
        LOGOS_TRY(auto m, l4ir::Map::make(doc_));
        std::vector<SqlType> ts;
        for (const auto& e: head) ts.push_back(e.type);
        LOGOS_TRY_VOID(set_types(m, ts));
        LOGOS_TRY_VOID(m.set_input(l4ir::Rel(join)));
        LOGOS_TRY(auto xs, scalars(head));
        LOGOS_TRY_VOID(m.set_scalars(xs));
        LOGOS_TRY(auto res, l4ir::Result::make(doc_));
        LOGOS_TRY_VOID(res.set_body(l4ir::Rel(m)));
        doc_.set_root(res.idl_map_.to_anyval());
        return {};
    }

private:
    const Program& prog_;
    TextPool& consts_;
    DlState& dl_;
    RowEnv& env_;
    lw::WritCtr& doc_;
    int cur_lit_{};

    // A scalar written: its node, and what the writer asks of it.
    struct Ex {
        enum class K: uint8_t { none, constant, column, outer, call };
        K kind{K::none};
        SqlType type;
        int index{};   // a column's, a frame value's
        l4ir::Scalar node;
        explicit operator bool() const noexcept { return kind != K::none; }
    };

    // A body being written: its row's columns, its literals (in the row's order at the
    // end), its predicates, its variables' values (a column, or a frame's value).
    struct Unit {
        int lo{};
        int lit{};
        l4ir::Rel rel;
    };
    struct Block {
        std::vector<SqlType> types;
        std::vector<Unit> units;
        std::vector<Ex> preds;
        std::map<int, Ex> home;
        std::map<const Expr*, int> agg_col;
    };

    void fail(Loc l, const std::string& what)
    {
        if (error.empty()) error = std::format("{}:{}:{}: {}", prog_.file, l.line, l.column, what);
    }
    void ungrounded()
    {
        if (error.empty()) error = "a rule's body has literals no order can ground";
    }

    // A write to a document fails only without memory: it ends the process, as in
    // analyze/bound.cpp.
    template <class T> static T must(logos::expected<T> r)
    {
        if (!r) [[unlikely]] {
            std::fputs("memoria: a Datalog rule's document: a write failed\n", stderr);
            std::abort();
        }
        if constexpr (!std::is_void_v<T>) return std::move(*r);
    }

    Ex constant(const Value& v, SqlType t)
    {
        auto n = must(l4ir::Lit::make(doc_));
        must(n.set_ty(l4::pack(t)));
        must(n.set_v(uint32_t(env_.values.size())));
        env_.values.push_back(v);
        return {Ex::K::constant, t, 0, l4ir::Scalar(n)};
    }
    Ex null(SqlType t) { return constant(Value::null_of(t.id), t); }
    Ex col(SqlType t, int i)
    {
        auto n = must(l4ir::Col::make(doc_));
        must(n.set_ty(l4::pack(t)));
        must(n.set_i(uint32_t(i)));
        return {Ex::K::column, t, i, l4ir::Scalar(n)};
    }
    Ex outer(SqlType t, int k)
    {
        auto n = must(l4ir::Outer::make(doc_));
        must(n.set_ty(l4::pack(t)));
        must(n.set_i(uint32_t(k)));
        return {Ex::K::outer, t, k, l4ir::Scalar(n)};
    }
    Ex call(DlFn f, SqlType t, const std::vector<Ex>& args)
    {
        auto n = must(l4ir::Call::make(doc_));
        must(n.set_ty(l4::pack(t)));
        must(n.set_args(must(scalars(args))));
        must(n.set_dl(uint8_t(f)));
        return {Ex::K::call, t, 0, l4ir::Scalar(n)};
    }

    // Whether `e`'s variables have values (an aggregate's outer ones).
    static bool homed(const ExprPtr& e, const Block& b)
    {
        std::set<int> n;
        needed(e, n);
        return std::ranges::all_of(n, [&](int v) { return b.home.contains(v); });
    }

    // ---- writing

    template <class N> Expected<void> set_types(N& n, const std::vector<SqlType>& ts)
    {
        LOGOS_TRY(auto s, Seq<int64_t>::make(doc_, std::max<size_t>(ts.size(), 1)));
        for (const auto& t: ts) { LOGOS_TRY_VOID(s.push_back(l4::pack(t))); }
        return n.set_types(s);
    }

    Expected<Seq<l4ir::Scalar>> scalars(const std::vector<Ex>& xs)
    {
        LOGOS_TRY(auto s, Seq<l4ir::Scalar>::make(doc_, std::max<size_t>(xs.size(), 1)));
        for (const auto& x: xs) { LOGOS_TRY_VOID(s.push_back(x.node)); }
        return s;
    }

    // A relation of `rel`, its columns `bind_cols` equal to `keys`.
    Expected<l4ir::Get> get(int rel, const std::vector<uint32_t>& bind_cols, const std::vector<Ex>& keys)
    {
        LOGOS_TRY(auto g, l4ir::Get::make(doc_));
        LOGOS_TRY_VOID(set_types(g, env_.relations[size_t(rel)]->types()));
        LOGOS_TRY_VOID(g.set_dl(uint32_t(rel)));
        if (!bind_cols.empty()) {
            LOGOS_TRY(auto bc, Seq<int64_t>::make(doc_, bind_cols.size()));
            for (uint32_t c: bind_cols) { LOGOS_TRY_VOID(bc.push_back(int64_t(c))); }
            LOGOS_TRY_VOID(g.set_bind_cols(bc));
            LOGOS_TRY(auto ks, scalars(keys));
            LOGOS_TRY_VOID(g.set_keys(ks));
        }
        return g;
    }

    // A literal of the body without input: `inner` per row, `corr` its frame's values.
    Expected<l4ir::Rel> apply(l4ir::Rel inner, const std::vector<Ex>& corr, uint8_t kind, const std::vector<SqlType>& ts)
    {
        LOGOS_TRY(auto a, l4ir::Apply::make(doc_));
        LOGOS_TRY_VOID(set_types(a, ts));
        LOGOS_TRY_VOID(a.set_inner(inner));
        LOGOS_TRY_VOID(a.set_kind(kind));
        if (!corr.empty()) {
            LOGOS_TRY(auto c, scalars(corr));
            LOGOS_TRY_VOID(a.set_corr(c));
        }
        return l4ir::Rel(a);
    }

    Expected<l4ir::Rel> unit_row()
    {
        LOGOS_TRY(auto v, l4ir::Values::make(doc_));
        LOGOS_TRY_VOID(set_types(v, {}));
        LOGOS_TRY_VOID(v.set_unit(uint8_t(1)));
        return l4ir::Rel(v);
    }

    void add(Block& b, int lo, l4ir::Rel r) { b.units.push_back(Unit{lo, cur_lit_, r}); }

    // The body's `Join`, its literals in their columns' order.
    Expected<l4ir::Join> block(Block& b)
    {
        std::ranges::stable_sort(b.units, {}, &Unit::lo);
        LOGOS_TRY(auto j, l4ir::Join::make(doc_));
        LOGOS_TRY_VOID(set_types(j, b.types));
        LOGOS_TRY(auto ins, Seq<l4ir::Rel>::make(doc_, std::max<size_t>(b.units.size(), 1)));
        LOGOS_TRY(auto lits, Seq<int64_t>::make(doc_, std::max<size_t>(b.units.size(), 1)));
        for (const auto& u: b.units) {
            LOGOS_TRY_VOID(ins.push_back(u.rel));
            LOGOS_TRY_VOID(lits.push_back(int64_t(u.lit)));
        }
        LOGOS_TRY_VOID(j.set_inputs(ins));
        LOGOS_TRY_VOID(j.set_lits(lits));
        LOGOS_TRY_VOID(j.set_kind(uint8_t(JoinKind::inner)));
        LOGOS_TRY_VOID(j.set_unplanned(uint8_t(1)));
        LOGOS_TRY_VOID(j.set_dl(uint8_t(1)));
        if (!b.preds.empty()) {
            LOGOS_TRY(auto ps, scalars(b.preds));
            LOGOS_TRY_VOID(j.set_preds(ps));
        }
        return j;
    }

    // ---- expressions (datalog_engine.cpp's before M5), a variable its value

    Ex expr(const ExprPtr& e, Block& b)
    {
        switch (e->op) {
            case ExprOp::var: {
                auto it = b.home.find(e->var);
                if (it == b.home.end()) {
                    fail(e->loc, std::format("variable {} is not bound here", e->name));
                    return null(type_of(e->kind));
                }
                return it->second;
            }
            case ExprOp::unnamed: return constant(Value::of_int(TypeId::int8, 0), SqlType{TypeId::int8});
            case ExprOp::constant: {
                const SqlType t = type_of(e->kind);
                if (t.id == TypeId::text) {
                    dl_.ordinal(e->text);
                    return constant(Value::of_text(TypeId::text, consts_.keep(e->text)), t);
                }
                if (auto v = dl_parse(t.id, e->text)) return constant(*v, t);
                fail(e->loc, std::format("'{}' is not a {}", e->text, to_string(e->kind)));
                return null(t);
            }
            case ExprOp::aggregate: {
                const int at = aggregate(e, b);
                if (at < 0) return null(type_of(e->kind));
                return col(b.types[size_t(at)], at);
            }
            case ExprOp::functor: {
                if (e->name == "range") {
                    fail(e->loc, "range(...) gives several values: it is allowed only as `X = range(...)`");
                }
                auto it = dl_functors().find(e->name);
                if (it == dl_functors().end()) fail(e->loc, std::format("functor '{}' is not known", e->name));
                std::vector<Ex> args;
                for (const auto& x: e->args) args.push_back(expr(x, b));
                return call(it == dl_functors().end() ? DlFn{} : it->second, type_of(e->kind), args);
            }
            case ExprOp::record: break;
        }
        return null(SqlType{TypeId::int8});
    }

    // An aggregate's literal (once): an `Apply` of its body's `Reduce`, its frame the outer
    // variables' values; its columns the aggregate's and its witnesses'. Its first column.
    int aggregate(const ExprPtr& e, Block& b)
    {
        if (auto it = b.agg_col.find(e.get()); it != b.agg_col.end()) return it->second;
        Block in;
        std::vector<Ex> corr;
        std::set<int> outer_vars;
        needed(e, outer_vars);
        for (int v: outer_vars) {
            auto it = b.home.find(v);
            if (it == b.home.end()) continue;
            in.home[v] = outer(it->second.type, int(corr.size()));
            corr.push_back(it->second);
        }
        const int saved_lit = cur_lit_;
        if (auto ok = body(e->body, in); !ok || !*ok) return -1;
        cur_lit_ = int(e->body.size());

        const std::string& fn = e->name;
        const AggFn f = fn == "count" ? AggFn::dl_count : fn == "sum" ? AggFn::dl_sum : fn == "min" ? AggFn::dl_min
                      : fn == "max" ? AggFn::dl_max : fn == "pick" ? AggFn::dl_pick : AggFn::dl_mean;
        Ex arg, by;
        if (!e->args.empty()) arg = expr(e->args[0], in);
        if (f == AggFn::dl_pick) by = expr(e->args[1], in);
        const SqlType type = f == AggFn::dl_count ? SqlType{TypeId::int8}
                           : f == AggFn::dl_mean ? SqlType{TypeId::float8}
                           : e->args.empty() ? SqlType{TypeId::int8} : type_of(e->args[0]->kind);
        std::vector<SqlType> out{type};
        std::vector<Ex> witnesses;
        std::vector<int> wvars;
        for (int w: e->witnesses) {
            auto it = in.home.find(w);
            if (it == in.home.end() || it->second.kind != Ex::K::column) continue;
            witnesses.push_back(it->second);
            out.push_back(it->second.type);
            wvars.push_back(w);
        }
        cur_lit_ = saved_lit;
        if (!error.empty()) return -1;

        auto made = [&]() -> Expected<l4ir::Rel> {
            LOGOS_TRY(auto join, block(in));
            LOGOS_TRY(auto a, l4ir::Agg::make(doc_));
            LOGOS_TRY_VOID(a.set_func(uint8_t(f)));
            LOGOS_TRY_VOID(a.set_ty(l4::pack(type)));
            if (arg) {
                LOGOS_TRY_VOID(a.set_arg(arg.node));
            }
            if (by) {
                LOGOS_TRY_VOID(a.set_arg2(by.node));
            }
            if (!witnesses.empty()) {
                LOGOS_TRY(auto ws, scalars(witnesses));
                LOGOS_TRY_VOID(a.set_witnesses(ws));
            }
            LOGOS_TRY(auto as, Seq<l4ir::Agg>::make(doc_, 1));
            LOGOS_TRY_VOID(as.push_back(a));
            LOGOS_TRY(auto red, l4ir::Reduce::make(doc_));
            LOGOS_TRY_VOID(set_types(red, out));
            LOGOS_TRY_VOID(red.set_input(l4ir::Rel(join)));
            LOGOS_TRY_VOID(red.set_aggs(as));
            return apply(l4ir::Rel(red), corr, uint8_t(JoinKind::inner), out);
        }();
        if (!made) {
            ungrounded();
            return -1;
        }
        const int at = int(b.types.size());
        b.types.insert(b.types.end(), out.begin(), out.end());
        add(b, at, *made);
        b.agg_col[e.get()] = at;
        for (size_t i = 0; i < wvars.size(); i++) {
            // A witness's variable: its value this column, unless an atom binds it.
            auto it = b.home.find(wvars[i]);
            if (it == b.home.end()) b.home[wvars[i]] = col(out[i + 1], at + 1 + int(i));
        }
        return at;
    }

    // ---- a body

    // An atom's or a negation's literal: its relation, its columns' values (none: the
    // column a new variable's, or `_`); keys of other columns an `Apply`'s frame.
    Expected<l4ir::Rel> keyed(int rel, const std::vector<std::pair<uint32_t, Ex>>& fixed, bool anti,
                              const std::vector<SqlType>& ts)
    {
        std::vector<uint32_t> bc;
        std::vector<Ex> keys, corr;
        for (const auto& [c, v]: fixed) {
            bc.push_back(c);
            if (v.kind == Ex::K::constant) {
                keys.push_back(v);
                continue;
            }
            keys.push_back(outer(v.type, int(corr.size())));
            corr.push_back(v);
        }
        LOGOS_TRY(auto g, get(rel, bc, keys));
        if (corr.empty() && !anti) return l4ir::Rel(g);
        return apply(l4ir::Rel(g), corr, anti ? uint8_t(5) : uint8_t(JoinKind::inner), anti ? std::vector<SqlType>{} : ts);
    }

    Expected<bool> body(const std::vector<Literal>& lits, Block& b)
    {
        // The atoms' columns, a variable's first one its value.
        std::vector<int> lo(lits.size(), -1);
        for (size_t li = 0; li < lits.size(); li++) {
            const Literal& l = lits[li];
            if (l.kind != LitKind::atom) continue;
            lo[li] = int(b.types.size());
            const auto& ts = env_.relations[size_t(l.atom.rel_id)]->types();
            b.types.insert(b.types.end(), ts.begin(), ts.end());
            for (size_t c = 0; c < l.atom.args.size(); c++) {
                const auto& x = l.atom.args[c];
                if (x->op == ExprOp::var && !b.home.contains(x->var)) b.home[x->var] = col(ts[c], lo[li] + int(c));
            }
        }

        // A variable no atom binds: by `X = e` (a range, an aggregate) whose values are bound.
        std::vector<bool> done(lits.size(), false);
        for (bool changed = true; changed;) {
            changed = false;
            for (size_t li = 0; li < lits.size(); li++) {
                const Literal& l = lits[li];
                if (done[li] || l.kind != LitKind::constraint || l.cond->name != "=") continue;
                cur_lit_ = int(li);
                for (int side = 0; side < 2 && !done[li]; side++) {
                    const auto& v = l.cond->args[size_t(side)];
                    const auto& other = l.cond->args[size_t(1 - side)];
                    const bool to_var = v->op == ExprOp::var && !b.home.contains(v->var);
                    const bool to_none = v->op == ExprOp::unnamed && other->op == ExprOp::aggregate;
                    const bool range = other->op == ExprOp::functor && other->name == "range";
                    if (!(to_var || to_none || (range && v->op != ExprOp::unnamed && homed(v, b))) || !homed(other, b)) continue;
                    if (range) {
                        std::vector<Ex> xs, refs;
                        for (const auto& x: other->args) {
                            xs.push_back(expr(x, b));
                            refs.push_back(outer(xs.back().type, int(xs.size()) - 1));
                        }
                        const SqlType t = type_of(other->kind);
                        LOGOS_TRY(auto f, l4ir::FlatMap::make(doc_));
                        LOGOS_TRY_VOID(set_types(f, {t}));
                        LOGOS_TRY(auto u, unit_row());
                        LOGOS_TRY_VOID(f.set_input(u));
                        LOGOS_TRY(auto rs, scalars(refs));
                        LOGOS_TRY_VOID(f.set_range(rs));
                        LOGOS_TRY(auto a, apply(l4ir::Rel(f), xs, uint8_t(JoinKind::inner), {t}));
                        const int at = int(b.types.size());
                        b.types.push_back(t);
                        add(b, at, a);
                        if (to_var) b.home[v->var] = col(t, at);
                        else b.preds.push_back(call(DlFn::eq, SqlType{TypeId::boolean}, {col(t, at), expr(v, b)}));      // one of them
                    }
                    else if (other->op == ExprOp::aggregate) {
                        const int at = aggregate(other, b);
                        if (at < 0) return false;
                        if (to_var) b.home[v->var] = col(b.types[size_t(at)], at);
                    }
                    else {
                        auto x = expr(other, b);
                        LOGOS_TRY(auto m, l4ir::Map::make(doc_));
                        LOGOS_TRY_VOID(set_types(m, {x.type}));
                        LOGOS_TRY(auto u, unit_row());
                        LOGOS_TRY_VOID(m.set_input(u));
                        LOGOS_TRY(auto xs, scalars({outer(x.type, 0)}));
                        LOGOS_TRY_VOID(m.set_scalars(xs));
                        LOGOS_TRY(auto a, apply(l4ir::Rel(m), {x}, uint8_t(JoinKind::inner), {x.type}));
                        const int at = int(b.types.size());
                        b.types.push_back(x.type);
                        add(b, at, a);
                        b.home[v->var] = col(x.type, at);
                    }
                    done[li] = true;
                    changed = true;
                }
            }
        }

        // The atoms, the negations, the other constraints.
        for (size_t li = 0; li < lits.size(); li++) {
            const Literal& l = lits[li];
            cur_lit_ = int(li);
            if (l.kind == LitKind::constraint) {
                if (done[li]) continue;
                std::set<int> n;
                needed(l.cond, n);
                if (!std::ranges::all_of(n, [&](int v) { return b.home.contains(v); })) {
                    ungrounded();
                    return false;
                }
                b.preds.push_back(expr(l.cond, b));
                continue;
            }
            const int rel = l.atom.rel_id;
            const auto& ts = env_.relations[size_t(rel)]->types();
            std::vector<std::pair<uint32_t, Ex>> fixed;
            for (size_t c = 0; c < l.atom.args.size(); c++) {
                const auto& x = l.atom.args[c];
                if (x->op == ExprOp::unnamed) continue;
                if (x->op == ExprOp::var) {
                    auto it = b.home.find(x->var);
                    if (it == b.home.end()) {
                        ungrounded();   // a negation's variable no literal binds
                        return false;
                    }
                    const Ex& h = it->second;
                    if (l.kind == LitKind::atom && h.kind == Ex::K::column) {
                        if (h.index != lo[li] + int(c)) {
                            b.preds.push_back(call(DlFn::eq, SqlType{TypeId::boolean}, {col(ts[c], lo[li] + int(c)), h}));
                        }
                        continue;
                    }
                    fixed.emplace_back(uint32_t(c), h);
                    continue;
                }
                if (!homed(x, b)) {
                    ungrounded();
                    return false;
                }
                Ex is = expr(x, b);
                // By variables of this body, which this very atom may bind, or one that waits for it: a key where they are bound before.
                std::set<int> of;
                needed(x, of);
                if (l.kind == LitKind::atom && std::ranges::any_of(of, [&](int v) { return b.home.at(v).kind == Ex::K::column; })) {
                    b.preds.push_back(call(DlFn::eq, SqlType{TypeId::boolean}, {col(ts[c], lo[li] + int(c)), is}));
                    continue;
                }
                fixed.emplace_back(uint32_t(c), std::move(is));
            }
            const bool anti = l.kind == LitKind::negation;
            LOGOS_TRY(auto u, keyed(rel, fixed, anti, ts));
            add(b, anti ? int(b.types.size()) : lo[li], u);
        }
        return error.empty();
    }
};

}   // namespace

std::optional<lw::WritCtr> rule_l4(const Program& prog, const Rule& r, TextPool& consts, DlState& dl, RowEnv& env, std::string& error)
{
    auto doc = lw::WritCtr::make(1024);
    if (!doc) {
        error = sql_message(doc.error());
        return std::nullopt;
    }
    RuleWriter w(prog, consts, dl, env, *doc);
    auto ok = w.rule(r);
    if (!w.error.empty()) {
        error = w.error;
        return std::nullopt;
    }
    if (!ok) {
        error = sql_message(ok.error());
        return std::nullopt;
    }
    return std::move(*doc);
}

}   // namespace memoria::sql
