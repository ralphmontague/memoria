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

// The row engine and L4 (docs/sql-l4-design.md, P2): lift, lower, plan_diff.

#include "l4_row.hpp"

#include "internal.hpp"
#include "row_planner.hpp"
#include "../core/core.hpp"

#include <cstring>
#include <format>
#include <ranges>
#include <set>
#include <unordered_map>

namespace memoria::sql {

namespace {

namespace lw = logos::writ;
namespace l4ir = ::memoria::sql::ir::l4;
using logos::idl::overloaded;
using logos::idl::Seq;

Unexpected lift_error(std::string what) { return sql_error("XX000", "L4 lift: " + what); }
Unexpected lower_error(std::string what) { return sql_error("XX000", "L4 lower: " + what); }

std::optional<uint8_t> flag(bool b) noexcept { return b ? std::optional<uint8_t>(1) : std::nullopt; }

template <class T> std::optional<T> nonzero(T v) noexcept { return v != T{} ? std::optional<T>(v) : std::nullopt; }

const char* pk_name(PK k)
{
    static const char* const names[] = {"one", "scan", "values", "filter", "project", "join", "aggregate", "sort", "limit",
                                        "distinct", "setop", "recursive", "worktable", "lookup", "extend", "range", "apply",
                                        "window", "external", "bind_join", "project_set", "lateral"};
    return size_t(k) < std::size(names) ? names[size_t(k)] : "?";
}

bool default_value(const Value& v) noexcept
{
    static const Value none;
    return v.type == none.type && v.null == none.null && v.s.data() == none.s.data() && v.s.size() == 0 &&
           std::memcmp(&v.n, &none.n, sizeof(v.n)) == 0;
}

uint64_t pack_coll(const BExpr& e) noexcept
{
    return uint64_t(e.coll_how) | uint64_t(e.coll_set) << 8 | uint64_t(e.coll) << 16 | uint64_t(e.coll_a) << 32 | uint64_t(e.coll_b) << 48;
}

void unpack_coll(BExpr& e, uint64_t v) noexcept
{
    e.coll_how = uint8_t(v);
    e.coll_set = (v >> 8) & 1;
    e.coll = uint16_t(v >> 16);
    e.coll_a = uint16_t(v >> 32);
    e.coll_b = uint16_t(v >> 48);
}

// ---- lift

class Lifter {
public:
    Lifter(lw::WritCtr& doc, RowEnv& env, const BlockLog* logical): doc_(doc), env_(env), logical_(logical) {}

    Expected<l4ir::Rel> rel(const Plan& p)
    {
        // A block or a join the planner made, unplanned (L3b); its own input (the node
        // itself: a block of one unit left as it was) as it is.
        const bool as_block = logical_ && !expanding_.contains(&p) && (logical_->blocks.contains(&p) || logical_->pairs.contains(&p));
        const auto key = std::make_pair(&p, as_block);
        if (auto it = rels_.find(key); it != rels_.end()) return it->second;
        Expected<l4ir::Rel> r = as_block ? unplanned(p) : rel_body(p);
        if (!r) return r;
        rels_.emplace(key, *r);
        return r;
    }

    Expected<l4ir::Scalar> scalar(const BExpr& e)
    {
        if (auto it = scalars_.find(&e); it != scalars_.end()) return it->second;
        LOGOS_TRY(l4ir::Scalar s, scalar_body(e));
        scalars_.emplace(&e, s);
        return s;
    }

private:
    lw::WritCtr& doc_;
    RowEnv& env_;
    const BlockLog* logical_;
    std::set<const Plan*> expanding_;
    std::vector<BExprP> kept_;
    std::map<std::pair<const Plan*, bool>, l4ir::Rel> rels_;
    std::map<const BExpr*, l4ir::Scalar> scalars_;
    std::map<const void*, uint32_t> objects_;

    template <class T> uint32_t object(std::vector<T>& v, const T& x)
    {
        auto [it, fresh] = objects_.try_emplace(x.get(), uint32_t(v.size()));
        if (fresh) v.push_back(x);
        return it->second;
    }

    Expected<Seq<int64_t>> ints(auto&& xs)
    {
        LOGOS_TRY(auto s, Seq<int64_t>::make(doc_, std::max<size_t>(xs.size(), 1)));
        for (auto x: xs) { LOGOS_TRY_VOID(s.push_back(int64_t(x))); }
        return s;
    }

    static std::optional<std::span<const uint8_t>> bytes(const std::vector<uint8_t>& b) { return std::span<const uint8_t>(b); }

    Expected<Seq<l4ir::Scalar>> list(const std::vector<BExprP>& xs)
    {
        LOGOS_TRY(auto s, Seq<l4ir::Scalar>::make(doc_, std::max<size_t>(xs.size(), 1)));
        for (const auto& x: xs) {
            if (!x) return lift_error("a null expression in a list");
            LOGOS_TRY(auto v, scalar(*x));
            LOGOS_TRY_VOID(s.push_back(v));
        }
        return s;
    }

    Expected<std::optional<Seq<l4ir::Scalar>>> opt_list(const std::vector<BExprP>& xs)
    {
        if (xs.empty()) return std::optional<Seq<l4ir::Scalar>>{};
        LOGOS_TRY(auto s, list(xs));
        return std::optional<Seq<l4ir::Scalar>>(s);
    }

    Expected<std::optional<l4ir::Scalar>> opt(const BExprP& x)
    {
        if (!x) return std::optional<l4ir::Scalar>{};
        LOGOS_TRY(auto s, scalar(*x));
        return std::optional<l4ir::Scalar>(s);
    }

    Expected<l4ir::Rel> input(const PlanP& in, const char* what, PK k)
    {
        if (!in) return lift_error(std::format("a {} node without its {}", pk_name(k), what));
        return rel(*in);
    }

    // Each field of `p` its L4 node does not keep is its default.
    Expected<void> unkept(const Plan& p, std::initializer_list<std::string_view> kept)
    {
        auto has = [&](std::string_view f) { return std::find(kept.begin(), kept.end(), f) != kept.end(); };
        auto check = [&](std::string_view f, bool dflt) -> Expected<void> {
            if (!dflt && !has(f)) return lift_error(std::format("a {} node's {}, which L4 does not keep", pk_name(p.kind), f));
            return {};
        };
        LOGOS_TRY_VOID(check("in", !p.in));
        LOGOS_TRY_VOID(check("in2", !p.in2));
        LOGOS_TRY_VOID(check("table", !p.table));
        LOGOS_TRY_VOID(check("series", !p.series));
        LOGOS_TRY_VOID(check("unnest", !p.unnest));
        LOGOS_TRY_VOID(check("srfs", p.srfs.empty()));
        LOGOS_TRY_VOID(check("rows", p.rows.empty()));
        LOGOS_TRY_VOID(check("pred", !p.pred));
        LOGOS_TRY_VOID(check("exprs", p.exprs.empty()));
        LOGOS_TRY_VOID(check("exprs2", p.exprs2.empty()));
        LOGOS_TRY_VOID(check("aggs", p.aggs.empty()));
        LOGOS_TRY_VOID(check("desc", p.desc.empty()));
        LOGOS_TRY_VOID(check("nulls_first", p.nulls_first.empty()));
        LOGOS_TRY_VOID(check("join", p.join == JoinKind::inner));
        LOGOS_TRY_VOID(check("setop", p.setop == SetOp::none));
        LOGOS_TRY_VOID(check("all", !p.all));
        LOGOS_TRY_VOID(check("limit", !p.limit));
        LOGOS_TRY_VOID(check("offset", !p.offset));
        LOGOS_TRY_VOID(check("with_ties", !p.with_ties));
        LOGOS_TRY_VOID(check("ndistinct", p.ndistinct == 0));
        LOGOS_TRY_VOID(check("cte", p.cte == 0));
        LOGOS_TRY_VOID(check("rel", !p.rel));
        LOGOS_TRY_VOID(check("delta", !p.delta));
        LOGOS_TRY_VOID(check("mode", p.mode == LookupMode{}));
        LOGOS_TRY_VOID(check("key_cols", p.key_cols.empty()));
        LOGOS_TRY_VOID(check("take", p.take.empty()));
        LOGOS_TRY_VOID(check("equal", p.equal.empty()));
        LOGOS_TRY_VOID(check("wins", p.wins.empty()));
        LOGOS_TRY_VOID(check("ext", !p.ext));
        LOGOS_TRY_VOID(check("pattern", p.pattern == -1));
        LOGOS_TRY_VOID(check("bind_cols", p.bind_cols.empty()));
        LOGOS_TRY_VOID(check("index", p.index == 0));
        LOGOS_TRY_VOID(check("gin", !p.gin));
        LOGOS_TRY_VOID(check("lo", !p.lo));
        LOGOS_TRY_VOID(check("hi", !p.hi));
        LOGOS_TRY_VOID(check("lo_strict", !p.lo_strict));
        LOGOS_TRY_VOID(check("hi_strict", !p.hi_strict));
        LOGOS_TRY_VOID(check("in_items", p.in_items.empty()));
        LOGOS_TRY_VOID(check("part", !p.part));
        LOGOS_TRY_VOID(check("jit", !p.jit));
        LOGOS_TRY_VOID(check("view", p.view == LookupView{}));
        LOGOS_TRY_VOID(check("sign", p.sign == 1));
        LOGOS_TRY_VOID(check("neg_cols", p.neg_cols.empty()));
        LOGOS_TRY_VOID(check("count_rows", !p.count_rows));
        return {};
    }

    // The fields every relation has.
    template <class N> Expected<void> common(N& n, const Plan& p)
    {
        LOGOS_TRY(auto ts, ints(std::views::transform(p.types, [](const SqlType& t) { return l4::pack(t); })));
        LOGOS_TRY_VOID(n.set_types(ts));
        if (!p.names.empty()) {
            LOGOS_TRY(auto ns, Seq<std::string_view>::make(doc_, p.names.size()));
            for (const auto& s: p.names) { LOGOS_TRY_VOID(ns.push_back(s)); }
            LOGOS_TRY_VOID(n.set_names(ns));
        }
        if (!p.origins.empty()) {
            LOGOS_TRY(auto os, ints(std::views::transform(p.origins, [](const ColumnOrigin& o) {
                                    return int64_t(uint64_t(o.table_oid) << 16 | uint16_t(o.column));
                                })));
            LOGOS_TRY_VOID(n.set_origins(os));
        }
        if (!p.coll_explicit.empty()) {
            std::vector<uint8_t> b(p.coll_explicit.begin(), p.coll_explicit.end());
            LOGOS_TRY_VOID(n.set_cexp(bytes(b)));
        }
        if (p.cols_used) { LOGOS_TRY_VOID(n.set_used(bytes(*p.cols_used))); }
        return {};
    }

    Expected<void> order_flags(auto& n, const Plan& p)
    {
        if (!p.desc.empty()) {
            std::vector<uint8_t> b(p.desc.begin(), p.desc.end());
            LOGOS_TRY_VOID(n.set_desc(bytes(b)));
        }
        if (!p.nulls_first.empty()) {
            std::vector<uint8_t> b(p.nulls_first.begin(), p.nulls_first.end());
            LOGOS_TRY_VOID(n.set_nulls_first(bytes(b)));
        }
        return {};
    }

    Expected<l4ir::Agg> agg(const AggSpec& a)
    {
        LOGOS_TRY(auto n, l4ir::Agg::make(doc_));
        LOGOS_TRY_VOID(n.set_func(uint8_t(a.fn)));
        LOGOS_TRY_VOID(n.set_ty(l4::pack(a.type)));
        LOGOS_TRY_VOID(n.set_distinct(flag(a.distinct)));
        LOGOS_TRY(auto x, opt(a.arg));
        LOGOS_TRY_VOID(n.set_arg(x));
        LOGOS_TRY(x, opt(a.arg2));
        LOGOS_TRY_VOID(n.set_arg2(x));
        LOGOS_TRY(auto o, opt_list(a.order));
        LOGOS_TRY_VOID(n.set_order(o));
        if (!a.desc.empty()) {
            std::vector<uint8_t> b(a.desc.begin(), a.desc.end());
            LOGOS_TRY_VOID(n.set_desc(bytes(b)));
        }
        if (!a.nulls_first.empty()) {
            std::vector<uint8_t> b(a.nulls_first.begin(), a.nulls_first.end());
            LOGOS_TRY_VOID(n.set_nulls_first(bytes(b)));
        }
        LOGOS_TRY(x, opt(a.filter));
        LOGOS_TRY_VOID(n.set_filter(x));
        LOGOS_TRY_VOID(n.set_json_flags(nonzero(a.json_flags)));
        LOGOS_TRY(x, opt(a.raw));
        LOGOS_TRY_VOID(n.set_raw(x));
        LOGOS_TRY(x, opt(a.raw2));
        LOGOS_TRY_VOID(n.set_raw2(x));
        LOGOS_TRY(o, opt_list(a.witnesses));
        LOGOS_TRY_VOID(n.set_witnesses(o));
        LOGOS_TRY(o, opt_list(a.direct));
        LOGOS_TRY_VOID(n.set_direct(o));
        return n;
    }

    static bool agg_default(const AggSpec& a)
    {
        return a.fn == AggFn{} && !a.distinct && !a.arg && !a.arg2 && a.order.empty() && a.desc.empty() && a.nulls_first.empty() &&
               !a.filter && a.type == SqlType{} && a.type.coll == 0 && !a.json_flags && !a.raw && !a.raw2 && a.witnesses.empty() &&
               a.direct.empty();
    }

    Expected<l4ir::WinSpec> win(const WinSpec& w)
    {
        LOGOS_TRY(auto n, l4ir::WinSpec::make(doc_));
        LOGOS_TRY_VOID(n.set_func(uint8_t(w.fn)));
        LOGOS_TRY_VOID(n.set_ty(l4::pack(w.type)));
        LOGOS_TRY(auto o, opt_list(w.args));
        LOGOS_TRY_VOID(n.set_args(o));
        if (w.fn == WinFn::aggregate || !agg_default(w.agg)) {
            LOGOS_TRY(auto a, agg(w.agg));
            LOGOS_TRY_VOID(n.set_agg(a));
        }
        LOGOS_TRY(o, opt_list(w.partition));
        LOGOS_TRY_VOID(n.set_partition(o));
        LOGOS_TRY(o, opt_list(w.order));
        LOGOS_TRY_VOID(n.set_order(o));
        if (!w.desc.empty()) {
            std::vector<uint8_t> b(w.desc.begin(), w.desc.end());
            LOGOS_TRY_VOID(n.set_desc(bytes(b)));
        }
        if (!w.nulls_first.empty()) {
            std::vector<uint8_t> b(w.nulls_first.begin(), w.nulls_first.end());
            LOGOS_TRY_VOID(n.set_nulls_first(bytes(b)));
        }
        LOGOS_TRY_VOID(n.set_mode(uint8_t(w.mode)));
        LOGOS_TRY_VOID(n.set_start(uint8_t(w.start.kind)));
        LOGOS_TRY(auto x, opt(w.start.n));
        LOGOS_TRY_VOID(n.set_start_n(x));
        LOGOS_TRY_VOID(n.set_end(uint8_t(w.end.kind)));
        LOGOS_TRY(x, opt(w.end.n));
        LOGOS_TRY_VOID(n.set_end_n(x));
        LOGOS_TRY_VOID(n.set_exclude(nonzero(uint8_t(w.exclude))));
        return n;
    }

    Expected<l4ir::Srf> srf(const SrfCall& s)
    {
        LOGOS_TRY(auto n, l4ir::Srf::make(doc_));
        LOGOS_TRY_VOID(n.set_kind(uint8_t(s.kind)));
        LOGOS_TRY_VOID(n.set_ty(l4::pack(s.type)));
        LOGOS_TRY(auto o, opt_list(s.args));
        LOGOS_TRY_VOID(n.set_args(o));
        LOGOS_TRY_VOID(n.set_tsrf(nonzero(s.tsrf)));
        LOGOS_TRY_VOID(n.set_jsrf(nonzero(uint8_t(s.jsrf))));
        LOGOS_TRY_VOID(n.set_jrec(nonzero(s.jrec)));
        if (s.shape != -1) { LOGOS_TRY_VOID(n.set_shape(s.shape)); }
        if (s.bshape != -1) { LOGOS_TRY_VOID(n.set_bshape(s.bshape)); }
        if (s.col != -1) { LOGOS_TRY_VOID(n.set_col(int32_t(s.col))); }
        if (s.jtable) { LOGOS_TRY_VOID(n.set_jtable(object(env_.jtables, s.jtable))); }
        if (s.ufn) { LOGOS_TRY_VOID(n.set_ufn(object(env_.functions, s.ufn))); }
        return n;
    }

    // The block or the join `p` the planner made, as it was given to the planner.
    Expected<l4ir::Rel> unplanned(const Plan& p)
    {
        expanding_.insert(&p);
        auto r = unplanned_body(p);
        expanding_.erase(&p);
        return r;
    }

    Expected<l4ir::Rel> unplanned_body(const Plan& p)
    {
        LOGOS_TRY(auto n, l4ir::Join::make(doc_));
        LOGOS_TRY_VOID(common(n, p));
        LOGOS_TRY_VOID(n.set_unplanned(uint8_t(1)));
        if (auto it = logical_->blocks.find(&p); it != logical_->blocks.end()) {
            const BlockLog::Block& b = it->second;
            int at = 0;
            LOGOS_TRY(auto ins, Seq<l4ir::Rel>::make(doc_, std::max<size_t>(b.units.size(), 1)));
            for (const auto& u: b.units) {
                if (u.lo != at || u.hi < u.lo || !u.plan) return lift_error("a block's units that do not tile its row");
                at = u.hi;
                LOGOS_TRY(auto x, rel(*u.plan));
                LOGOS_TRY_VOID(ins.push_back(x));
            }
            if (at != b.width) return lift_error(std::format("a block's units of {} columns, its row {}", at, b.width));
            LOGOS_TRY_VOID(n.set_inputs(ins));
            LOGOS_TRY_VOID(n.set_kind(uint8_t(JoinKind::inner)));
            LOGOS_TRY(auto cs, list(b.conjuncts));
            LOGOS_TRY_VOID(n.set_preds(cs));
            return l4ir::Rel(n);
        }
        const BlockLog::Pair& j = logical_->pairs.at(&p);
        LOGOS_TRY(auto l, rel(*j.lp));
        LOGOS_TRY(auto r, rel(*j.rp));
        LOGOS_TRY(auto ins, Seq<l4ir::Rel>::make(doc_, 2));
        LOGOS_TRY_VOID(ins.push_back(l));
        LOGOS_TRY_VOID(ins.push_back(r));
        LOGOS_TRY_VOID(n.set_inputs(ins));
        LOGOS_TRY_VOID(n.set_kind(uint8_t(j.kind)));
        LOGOS_TRY_VOID(n.set_pair(flag(j.kind == JoinKind::inner || j.kind == JoinKind::cross)));
        if (j.cond) {
            // Its ON over the two sides (the canonical row's slots lo.. as 0..).
            std::vector<int> local(size_t(j.width), 0);
            for (int i = j.lo; i < j.width; i++) local[size_t(i)] = i - j.lo;
            kept_.push_back(remap(j.cond, local));   // alive while the lift lasts: scalars are by address
            LOGOS_TRY(auto c, scalar(*kept_.back()));
            LOGOS_TRY_VOID(n.set_pred(c));
        }
        return l4ir::Rel(n);
    }

    Expected<l4ir::Rel> rel_body(const Plan& p)
    {
        switch (p.kind) {
            case PK::one:
            case PK::values: {
                LOGOS_TRY_VOID(unkept(p, {"rows"}));
                LOGOS_TRY(auto n, l4ir::Values::make(doc_));
                LOGOS_TRY_VOID(common(n, p));
                if (p.kind == PK::one) {
                    if (!p.rows.empty()) return lift_error("a one node with rows");
                    LOGOS_TRY_VOID(n.set_unit(uint8_t(1)));
                }
                else {
                    LOGOS_TRY(auto rows, Seq<l4ir::Row>::make(doc_, std::max<size_t>(p.rows.size(), 1)));
                    for (const auto& r: p.rows) {
                        LOGOS_TRY(auto row, l4ir::Row::make(doc_));
                        LOGOS_TRY(auto items, list(r));
                        LOGOS_TRY_VOID(row.set_items(items));
                        LOGOS_TRY_VOID(rows.push_back(row));
                    }
                    LOGOS_TRY_VOID(n.set_rows(rows));
                }
                return l4ir::Rel(n);
            }
            case PK::scan:
            case PK::external:
            case PK::worktable: {
                LOGOS_TRY_VOID(unkept(p, {"table", "ext", "cte", "pattern", "bind_cols", "exprs", "index", "lo", "hi", "lo_strict",
                                          "hi_strict", "in_items", "gin", "part"}));
                LOGOS_TRY(auto n, l4ir::Get::make(doc_));
                LOGOS_TRY_VOID(common(n, p));
                if (p.kind == PK::scan) {
                    if (!p.table || p.ext || p.cte) return lift_error("a scan without its table, or with another source");
                    LOGOS_TRY_VOID(n.set_table(object(env_.tables, p.table)));
                }
                else if (p.kind == PK::external) {
                    if (!p.ext || p.table || p.cte) return lift_error("an external node without its relation, or with another source");
                    LOGOS_TRY_VOID(n.set_ext(object(env_.externals, p.ext)));
                }
                else {
                    if (p.table || p.ext) return lift_error("a worktable node with another source");
                    LOGOS_TRY_VOID(n.set_work(int32_t(p.cte)));
                }
                if (p.pattern != -1) { LOGOS_TRY_VOID(n.set_pattern(p.pattern)); }
                if (!p.bind_cols.empty()) {
                    LOGOS_TRY(auto b, ints(p.bind_cols));
                    LOGOS_TRY_VOID(n.set_bind_cols(b));
                }
                LOGOS_TRY(auto ks, opt_list(p.exprs));
                LOGOS_TRY_VOID(n.set_keys(ks));
                LOGOS_TRY_VOID(n.set_index(nonzero(p.index)));
                LOGOS_TRY(auto x, opt(p.lo));
                LOGOS_TRY_VOID(n.set_lo(x));
                LOGOS_TRY(x, opt(p.hi));
                LOGOS_TRY_VOID(n.set_hi(x));
                LOGOS_TRY_VOID(n.set_strict(nonzero(uint8_t(int(p.lo_strict) | int(p.hi_strict) << 1))));
                LOGOS_TRY(auto in, opt_list(p.in_items));
                LOGOS_TRY_VOID(n.set_in_items(in));
                if (p.gin) { LOGOS_TRY_VOID(n.set_gin(object(env_.gins, p.gin))); }
                if (p.part) { LOGOS_TRY_VOID(n.set_part(object(env_.parts, p.part))); }
                return l4ir::Rel(n);
            }
            case PK::filter: {
                LOGOS_TRY_VOID(unkept(p, {"in", "pred"}));
                LOGOS_TRY(auto n, l4ir::Filter::make(doc_));
                LOGOS_TRY_VOID(common(n, p));
                LOGOS_TRY(auto in, input(p.in, "input", p.kind));
                LOGOS_TRY_VOID(n.set_input(in));
                if (!p.pred) return lift_error("a filter without its predicate");
                LOGOS_TRY(auto pr, scalar(*p.pred));
                LOGOS_TRY_VOID(n.set_pred(pr));
                return l4ir::Rel(n);
            }
            case PK::project: {
                LOGOS_TRY_VOID(unkept(p, {"in", "exprs"}));
                LOGOS_TRY(auto n, l4ir::Map::make(doc_));
                LOGOS_TRY_VOID(common(n, p));
                LOGOS_TRY(auto in, input(p.in, "input", p.kind));
                LOGOS_TRY_VOID(n.set_input(in));
                LOGOS_TRY(auto xs, list(p.exprs));
                LOGOS_TRY_VOID(n.set_scalars(xs));
                return l4ir::Rel(n);
            }
            case PK::join:
            case PK::bind_join: {
                LOGOS_TRY_VOID(unkept(p, {"in", "in2", "join", "pred", "exprs", "exprs2"}));
                LOGOS_TRY(auto n, l4ir::Join::make(doc_));
                LOGOS_TRY_VOID(common(n, p));
                LOGOS_TRY(auto l, input(p.in, "left input", p.kind));
                LOGOS_TRY(auto r, input(p.in2, "right input", p.kind));
                LOGOS_TRY(auto ins, Seq<l4ir::Rel>::make(doc_, 2));
                LOGOS_TRY_VOID(ins.push_back(l));
                LOGOS_TRY_VOID(ins.push_back(r));
                LOGOS_TRY_VOID(n.set_inputs(ins));
                LOGOS_TRY_VOID(n.set_kind(uint8_t(p.join)));
                LOGOS_TRY(auto x, opt(p.pred));
                LOGOS_TRY_VOID(n.set_pred(x));
                if (!p.exprs.empty() || !p.exprs2.empty()) {
                    LOGOS_TRY(auto lk, list(p.exprs));
                    LOGOS_TRY(auto rk, list(p.exprs2));
                    LOGOS_TRY_VOID(n.set_lkeys(lk));
                    LOGOS_TRY_VOID(n.set_rkeys(rk));
                }
                LOGOS_TRY_VOID(n.set_bind(flag(p.kind == PK::bind_join)));
                return l4ir::Rel(n);
            }
            case PK::aggregate: {
                LOGOS_TRY_VOID(unkept(p, {"in", "exprs", "aggs", "count_rows"}));
                LOGOS_TRY(auto n, l4ir::Reduce::make(doc_));
                LOGOS_TRY_VOID(common(n, p));
                LOGOS_TRY(auto in, input(p.in, "input", p.kind));
                LOGOS_TRY_VOID(n.set_input(in));
                LOGOS_TRY(auto ks, opt_list(p.exprs));
                LOGOS_TRY_VOID(n.set_keys(ks));
                if (!p.aggs.empty()) {
                    LOGOS_TRY(auto as, Seq<l4ir::Agg>::make(doc_, p.aggs.size()));
                    for (const auto& a: p.aggs) {
                        LOGOS_TRY(auto x, agg(a));
                        LOGOS_TRY_VOID(as.push_back(x));
                    }
                    LOGOS_TRY_VOID(n.set_aggs(as));
                }
                LOGOS_TRY_VOID(n.set_count_rows(flag(p.count_rows)));
                return l4ir::Rel(n);
            }
            case PK::distinct: {
                LOGOS_TRY_VOID(unkept(p, {"in", "exprs", "ndistinct"}));
                LOGOS_TRY(auto n, l4ir::Distinct::make(doc_));
                LOGOS_TRY_VOID(common(n, p));
                LOGOS_TRY(auto in, input(p.in, "input", p.kind));
                LOGOS_TRY_VOID(n.set_input(in));
                if (p.ndistinct < 0) return lift_error("a distinct node of a negative ndistinct");
                LOGOS_TRY_VOID(n.set_on(nonzero(uint32_t(p.ndistinct))));
                LOGOS_TRY(auto ks, opt_list(p.exprs));
                LOGOS_TRY_VOID(n.set_keys(ks));
                return l4ir::Rel(n);
            }
            case PK::sort:
            case PK::limit: {
                LOGOS_TRY_VOID(unkept(p, {"in", "exprs", "desc", "nulls_first", "limit", "offset", "with_ties"}));
                LOGOS_TRY(auto n, l4ir::TopK::make(doc_));
                LOGOS_TRY_VOID(common(n, p));
                LOGOS_TRY(auto in, input(p.in, "input", p.kind));
                LOGOS_TRY_VOID(n.set_input(in));
                LOGOS_TRY(auto ks, opt_list(p.exprs));
                LOGOS_TRY_VOID(n.set_keys(ks));
                LOGOS_TRY_VOID(order_flags(n, p));
                if (p.kind == PK::sort && (p.limit || p.offset || p.with_ties)) return lift_error("a sort node with a limit");
                LOGOS_TRY(auto x, opt(p.limit));
                LOGOS_TRY_VOID(n.set_limit(x));
                LOGOS_TRY(x, opt(p.offset));
                LOGOS_TRY_VOID(n.set_offset(x));
                LOGOS_TRY_VOID(n.set_ties(flag(p.with_ties)));
                LOGOS_TRY_VOID(n.set_presorted(flag(p.kind == PK::limit)));
                return l4ir::Rel(n);
            }
            case PK::setop: {
                LOGOS_TRY_VOID(unkept(p, {"in", "in2", "setop", "all"}));
                LOGOS_TRY(auto n, l4ir::SetOp::make(doc_));
                LOGOS_TRY_VOID(common(n, p));
                LOGOS_TRY(auto l, input(p.in, "left input", p.kind));
                LOGOS_TRY(auto r, input(p.in2, "right input", p.kind));
                LOGOS_TRY(auto ins, Seq<l4ir::Rel>::make(doc_, 2));
                LOGOS_TRY_VOID(ins.push_back(l));
                LOGOS_TRY_VOID(ins.push_back(r));
                LOGOS_TRY_VOID(n.set_inputs(ins));
                LOGOS_TRY_VOID(n.set_op(uint8_t(p.setop)));
                LOGOS_TRY_VOID(n.set_all(flag(p.all)));
                return l4ir::Rel(n);
            }
            case PK::recursive: {
                LOGOS_TRY_VOID(unkept(p, {"in", "in2", "cte", "all"}));
                LOGOS_TRY(auto b, l4ir::Binding::make(doc_));
                LOGOS_TRY_VOID(b.set_work(int32_t(p.cte)));
                LOGOS_TRY_VOID(b.set_merge(uint8_t(p.all ? 1 : 0)));
                LOGOS_TRY(auto init, input(p.in, "anchor", p.kind));
                LOGOS_TRY(auto step, input(p.in2, "recursive term", p.kind));
                LOGOS_TRY_VOID(b.set_init(init));
                LOGOS_TRY_VOID(b.set_step(step));
                LOGOS_TRY(auto bs, Seq<l4ir::Binding>::make(doc_, 1));
                LOGOS_TRY_VOID(bs.push_back(b));
                LOGOS_TRY(auto n, l4ir::LetRec::make(doc_));
                LOGOS_TRY_VOID(common(n, p));
                LOGOS_TRY_VOID(n.set_bindings(bs));
                return l4ir::Rel(n);
            }
            case PK::window: {
                LOGOS_TRY_VOID(unkept(p, {"in", "wins"}));
                LOGOS_TRY(auto n, l4ir::Window::make(doc_));
                LOGOS_TRY_VOID(common(n, p));
                LOGOS_TRY(auto in, input(p.in, "input", p.kind));
                LOGOS_TRY_VOID(n.set_input(in));
                LOGOS_TRY(auto ws, Seq<l4ir::WinSpec>::make(doc_, std::max<size_t>(p.wins.size(), 1)));
                for (const auto& w: p.wins) {
                    LOGOS_TRY(auto x, win(w));
                    LOGOS_TRY_VOID(ws.push_back(x));
                }
                LOGOS_TRY_VOID(n.set_specs(ws));
                return l4ir::Rel(n);
            }
            case PK::project_set:
            case PK::range: {
                LOGOS_TRY_VOID(unkept(p, {"in", "srfs", "exprs", "series", "unnest"}));
                LOGOS_TRY(auto n, l4ir::FlatMap::make(doc_));
                LOGOS_TRY_VOID(common(n, p));
                LOGOS_TRY(auto in, input(p.in, "input", p.kind));
                LOGOS_TRY_VOID(n.set_input(in));
                if (p.kind == PK::project_set) {
                    if (!p.exprs.empty() || p.series || p.unnest) return lift_error("a project_set node with a range's fields");
                    LOGOS_TRY(auto ss, Seq<l4ir::Srf>::make(doc_, std::max<size_t>(p.srfs.size(), 1)));
                    for (const auto& s: p.srfs) {
                        LOGOS_TRY(auto x, srf(s));
                        LOGOS_TRY_VOID(ss.push_back(x));
                    }
                    LOGOS_TRY_VOID(n.set_srfs(ss));
                }
                else {
                    if (!p.srfs.empty()) return lift_error("a range node with set-returning functions");
                    LOGOS_TRY(auto rg, list(p.exprs));
                    LOGOS_TRY_VOID(n.set_range(rg));
                    LOGOS_TRY_VOID(n.set_series(flag(p.series)));
                    LOGOS_TRY_VOID(n.set_unnest(flag(p.unnest)));
                }
                return l4ir::Rel(n);
            }
            case PK::lateral: {
                LOGOS_TRY_VOID(unkept(p, {"in", "in2", "exprs", "join", "pred"}));
                LOGOS_TRY(auto n, l4ir::Apply::make(doc_));
                LOGOS_TRY_VOID(common(n, p));
                if (p.in) {   // none: a LATERAL unit of a block (its frame over the block's row)
                    LOGOS_TRY(auto in, rel(*p.in));
                    LOGOS_TRY_VOID(n.set_input(in));
                }
                LOGOS_TRY(auto inner, input(p.in2, "inner", p.kind));
                LOGOS_TRY_VOID(n.set_inner(inner));
                LOGOS_TRY_VOID(n.set_kind(uint8_t(p.join)));
                LOGOS_TRY(auto c, opt_list(p.exprs));
                LOGOS_TRY_VOID(n.set_corr(c));
                LOGOS_TRY(auto x, opt(p.pred));
                LOGOS_TRY_VOID(n.set_pred(x));
                return l4ir::Rel(n);
            }
            case PK::lookup:
            case PK::extend:
            case PK::apply: return lift_error(std::format("a {} node (Datalog's: lowered from its program, P6)", pk_name(p.kind)));
        }
        return lift_error(std::format("a node of kind {}", int(p.kind)));
    }

    // Each field of `e` its scalar does not keep is its default.
    Expected<void> unkept(const BExpr& e, std::initializer_list<std::string_view> kept)
    {
        auto has = [&](std::string_view f) { return std::find(kept.begin(), kept.end(), f) != kept.end(); };
        auto check = [&](std::string_view f, bool dflt) -> Expected<void> {
            if (!dflt && !has(f)) return lift_error(std::format("an expression of kind {}'s {}, which L4 does not keep", int(e.kind), f));
            return {};
        };
        LOGOS_TRY_VOID(check("val", e.kind == BK::constant || default_value(e.val)));
        LOGOS_TRY_VOID(check("dl", e.dl == DlFn{}));
        LOGOS_TRY_VOID(check("args", e.args.empty()));
        LOGOS_TRY_VOID(check("else_", !e.else_));
        LOGOS_TRY_VOID(check("lhs", !e.lhs));
        LOGOS_TRY_VOID(check("items", e.items.empty()));
        LOGOS_TRY_VOID(check("sub", !e.sub));
        LOGOS_TRY_VOID(check("jspec", !e.jspec));
        LOGOS_TRY_VOID(check("ufn", !e.ufn));
        return {};
    }

    // The fields every scalar has; `index` its own unless the kind's main field is it.
    template <class N> Expected<void> common(N& n, const BExpr& e, bool index = true)
    {
        LOGOS_TRY_VOID(n.set_ty(l4::pack(e.type)));
        LOGOS_TRY_VOID(n.set_func(nonzero(uint32_t(e.fn))));
        if (index) { LOGOS_TRY_VOID(n.set_index(nonzero(int32_t(e.index)))); }
        LOGOS_TRY_VOID(n.set_neg(flag(e.negated)));
        LOGOS_TRY_VOID(n.set_flag(flag(e.flag)));
        LOGOS_TRY_VOID(n.set_coll(nonzero(pack_coll(e))));
        LOGOS_TRY_VOID(n.set_cpos(nonzero(uint64_t(e.coll_pos) | uint64_t(e.coll_pos2) << 32)));
        if (!e.key.empty()) { LOGOS_TRY_VOID(n.set_key(std::string_view(e.key))); }
        if (!e.name.empty()) { LOGOS_TRY_VOID(n.set_name(std::string_view(e.name))); }
        return {};
    }

    Expected<l4ir::Scalar> scalar_body(const BExpr& e)
    {
        switch (e.kind) {
            case BK::constant: {
                LOGOS_TRY_VOID(unkept(e, {"val"}));
                LOGOS_TRY(auto n, l4ir::Lit::make(doc_));
                LOGOS_TRY_VOID(common(n, e));
                LOGOS_TRY_VOID(n.set_v(uint32_t(env_.values.size())));
                env_.values.push_back(e.val);
                return l4ir::Scalar(n);
            }
            case BK::column: {
                LOGOS_TRY_VOID(unkept(e, {}));
                if (e.index < 0) return lift_error(std::format("a column of a negative slot {}", e.index));
                LOGOS_TRY(auto n, l4ir::Col::make(doc_));
                LOGOS_TRY_VOID(common(n, e, false));
                LOGOS_TRY_VOID(n.set_i(uint32_t(e.index)));
                return l4ir::Scalar(n);
            }
            case BK::outer: {
                LOGOS_TRY_VOID(unkept(e, {}));
                if (e.index < 0) return lift_error(std::format("an outer column of a negative slot {}", e.index));
                LOGOS_TRY(auto n, l4ir::Outer::make(doc_));
                LOGOS_TRY_VOID(common(n, e, false));
                LOGOS_TRY_VOID(n.set_i(uint32_t(e.index)));
                return l4ir::Scalar(n);
            }
            case BK::param: {
                LOGOS_TRY_VOID(unkept(e, {}));
                if (e.index < 0) return lift_error(std::format("a parameter of a negative number {}", e.index));
                LOGOS_TRY(auto n, l4ir::Param::make(doc_));
                LOGOS_TRY_VOID(common(n, e, false));
                LOGOS_TRY_VOID(n.set_n(uint32_t(e.index)));
                return l4ir::Scalar(n);
            }
            case BK::call:
            case BK::dl: {
                LOGOS_TRY_VOID(unkept(e, {"args", "ufn", "dl", "val", "items"}));
                LOGOS_TRY(auto n, l4ir::Call::make(doc_));
                LOGOS_TRY_VOID(common(n, e));
                if (!default_value(e.val)) {
                    LOGOS_TRY_VOID(n.set_v(uint32_t(env_.values.size())));
                    env_.values.push_back(e.val);
                }
                LOGOS_TRY(auto its, opt_list(e.items));
                LOGOS_TRY_VOID(n.set_items(its));
                LOGOS_TRY_VOID(n.set_scoped(flag(e.kind == BK::call && e.fn == Fn::domain_check)));
                LOGOS_TRY(auto as, list(e.args));
                LOGOS_TRY_VOID(n.set_args(as));
                if (e.ufn) { LOGOS_TRY_VOID(n.set_ufn(object(env_.functions, e.ufn))); }
                if (e.kind == BK::dl) { LOGOS_TRY_VOID(n.set_dl(uint8_t(e.dl))); }
                return l4ir::Scalar(n);
            }
            case BK::case_: {
                LOGOS_TRY_VOID(unkept(e, {"args", "else_"}));
                LOGOS_TRY(auto n, l4ir::Case::make(doc_));
                LOGOS_TRY_VOID(common(n, e));
                LOGOS_TRY(auto as, list(e.args));
                LOGOS_TRY_VOID(n.set_args(as));
                LOGOS_TRY(auto x, opt(e.else_));
                LOGOS_TRY_VOID(n.set_otherwise(x));
                return l4ir::Scalar(n);
            }
            case BK::cast: {
                LOGOS_TRY_VOID(unkept(e, {"args"}));
                if (e.args.size() != 1 || !e.args[0]) return lift_error(std::format("a cast of {} arguments", e.args.size()));
                LOGOS_TRY(auto n, l4ir::Cast::make(doc_));
                LOGOS_TRY_VOID(common(n, e));
                LOGOS_TRY(auto a, scalar(*e.args[0]));
                LOGOS_TRY_VOID(n.set_arg(a));
                return l4ir::Scalar(n);
            }
            case BK::is_null:
            case BK::is_bool:
            case BK::is_distinct:
            case BK::in_list:
            case BK::like:
            case BK::any_array: {
                LOGOS_TRY_VOID(unkept(e, {"args"}));
                const uint8_t op = e.kind == BK::is_null ? 1 : e.kind == BK::is_bool ? 2 : e.kind == BK::is_distinct ? 3
                                 : e.kind == BK::in_list ? 4 : e.kind == BK::like ? 5 : 6;
                LOGOS_TRY(auto n, l4ir::Test::make(doc_));
                LOGOS_TRY_VOID(common(n, e));
                LOGOS_TRY_VOID(n.set_op(op));
                LOGOS_TRY(auto as, list(e.args));
                LOGOS_TRY_VOID(n.set_args(as));
                return l4ir::Scalar(n);
            }
            case BK::exists:
            case BK::scalar_sub:
            case BK::in_sub:
            case BK::array_sub: {
                LOGOS_TRY_VOID(unkept(e, {"args", "lhs", "items", "sub"}));
                const uint8_t op = e.kind == BK::exists ? 1 : e.kind == BK::scalar_sub ? 2 : e.kind == BK::in_sub ? 3 : 4;
                if (!e.sub) return lift_error("a subquery without its plan");
                LOGOS_TRY(auto n, l4ir::Sub::make(doc_));
                LOGOS_TRY_VOID(common(n, e));
                LOGOS_TRY_VOID(n.set_op(op));
                LOGOS_TRY(auto r, rel(*e.sub));
                LOGOS_TRY_VOID(n.set_rel(r));
                LOGOS_TRY(auto c, opt_list(e.args));
                LOGOS_TRY_VOID(n.set_corr(c));
                LOGOS_TRY(auto x, opt(e.lhs));
                LOGOS_TRY_VOID(n.set_lhs(x));
                LOGOS_TRY(auto it, opt_list(e.items));
                LOGOS_TRY_VOID(n.set_items(it));
                return l4ir::Scalar(n);
            }
            case BK::agg:
            case BK::window:
            case BK::srf: {
                LOGOS_TRY_VOID(unkept(e, {}));
                LOGOS_TRY(auto n, l4ir::Slot::make(doc_));
                LOGOS_TRY_VOID(common(n, e, false));
                LOGOS_TRY_VOID(n.set_of(uint8_t(e.kind == BK::agg ? 1 : e.kind == BK::window ? 2 : 3)));
                LOGOS_TRY_VOID(n.set_index(int32_t(e.index)));
                return l4ir::Scalar(n);
            }
            case BK::json_expr: {
                LOGOS_TRY_VOID(unkept(e, {"args", "lhs", "else_", "jspec"}));
                if (!e.jspec) return lift_error("a JSON expression without its specification");
                LOGOS_TRY(auto n, l4ir::JsonExpr::make(doc_));
                LOGOS_TRY_VOID(common(n, e));
                LOGOS_TRY(auto as, list(e.args));
                LOGOS_TRY_VOID(n.set_args(as));
                LOGOS_TRY(auto x, opt(e.lhs));
                LOGOS_TRY_VOID(n.set_lhs(x));
                LOGOS_TRY(x, opt(e.else_));
                LOGOS_TRY_VOID(n.set_otherwise(x));
                LOGOS_TRY_VOID(n.set_spec(object(env_.jspecs, e.jspec)));
                return l4ir::Scalar(n);
            }
        }
        return lift_error(std::format("an expression of kind {}", int(e.kind)));
    }
};

// ---- lower

class Lowerer {
public:
    explicit Lowerer(const RowEnv& env): env_(env) {}

    Expected<PlanP> rel(l4ir::Rel::Ref r)
    {
        if (!r) return lower_error("a relation of no kind");
        if (auto it = rels_.find(r.id()); it != rels_.end()) return it->second;
        LOGOS_TRY(PlanP p, rel_body(r));
        rels_.emplace(r.id(), p);
        return p;
    }

    Expected<BExprP> scalar(l4ir::Scalar::Ref s)
    {
        if (!s) return lower_error("a scalar of no kind");
        if (auto it = scalars_.find(s.id()); it != scalars_.end()) return it->second;
        LOGOS_TRY(BExprP e, scalar_body(s));
        scalars_.emplace(s.id(), e);
        return e;
    }

    void each_scalar(const std::function<void(const void*, const BExprP&)>& f) const
    {
        for (const auto& [id, e]: scalars_) f(id, e);
    }
    bool lowered(const void* node) const { return scalars_.contains(node) || rels_.contains(node); }

private:
    const RowEnv& env_;
    std::unordered_map<const void*, PlanP> rels_;
    std::unordered_map<const void*, BExprP> scalars_;

    // ---- P6: Datalog's rules

    // `e` with each frame value (BK::outer) `to(index)`.
    static BExprP map_outer(const BExprP& e, const std::function<BExprP(const BExpr&)>& to)
    {
        if (!e) return e;
        if (e->kind == BK::outer) return to(*e);
        auto c = std::make_shared<BExpr>(*e);
        for (size_t i = 0; i < row_args(*c); i++) c->args[i] = map_outer(c->args[i], to);
        c->lhs = map_outer(c->lhs, to);
        for (auto& a: c->items) a = map_outer(a, to);
        c->else_ = map_outer(c->else_, to);
        set_key(*c);
        return c;
    }

    // An Apply's frame values in `e` as the values `corr` (over the block's row).
    static BExprP subst(const BExprP& e, const std::vector<BExprP>& corr)
    {
        return map_outer(e, [&](const BExpr& o) { return corr.at(size_t(o.index)); });
    }

    // A frame value of an aggregate's body as the input row's column `frame[index]`.
    static BExprP reframe(const BExprP& e, const std::vector<int>* frame)
    {
        if (!frame) return e;
        return map_outer(e, [&](const BExpr& o) {
            auto c = std::make_shared<BExpr>(o);
            c->index = frame->at(size_t(o.index));
            set_key(*c);
            return c;
        });
    }

    Expected<std::vector<std::pair<uint32_t, BExprP>>> keyed(const l4ir::Get::Ref& g, const std::vector<BExprP>& corr,
                                                             const std::vector<int>* frame)
    {
        std::vector<std::pair<uint32_t, BExprP>> r;
        LOGOS_TRY(auto ks, list(g.keys()));
        const auto bc = g.bind_cols();
        if (ks.size() != (bc ? bc->size() : 0)) return lower_error("a Datalog relation's keys unpaired with its columns");
        for (size_t i = 0; i < ks.size(); i++) r.emplace_back(uint32_t((*bc)[i]), reframe(subst(ks[i], corr), frame));
        return r;
    }

    Expected<Relation*> dl_rel(const l4ir::Get::Ref& g)
    {
        if (!g.dl()) return lower_error("a Datalog literal of no relation");
        return object(env_.relations, *g.dl(), "Datalog relation");
    }

    // A rule's body (an aggregate's: `frame`, its frame values the input row's columns),
    // planned by the row engine's planner.
    Expected<DlPlanned> dl_block(const l4ir::Join::Ref& j, bool in_aggregate, const std::vector<BExprP>& after, const std::vector<int>* frame)
    {
        DlBlock b;
        const auto ins = j.inputs();
        const auto lits = j.lits();
        int at = 0;
        for (size_t i = 0; i < ins.size(); i++) {
            DlUnit u;
            u.lit = lits ? int((*lits)[i]) : -1;
            const size_t w = l4::width(ins[i]);
            u.lo = at;
            u.hi = at + int(w);
            at = u.hi;
            LOGOS_TRY_VOID(ins[i].visit(overloaded{
                [&](const l4ir::Get::Ref& g) -> Expected<void> {
                    u.kind = DlUnit::Kind::atom;
                    LOGOS_TRY(u.rel, dl_rel(g));
                    LOGOS_TRY(u.fixed, keyed(g, {}, frame));
                    return {};
                },
                [&](const l4ir::Apply::Ref& a) -> Expected<void> {
                    if (a.input()) return lower_error("a Datalog literal's Apply with an input");
                    LOGOS_TRY(auto corr, list(a.corr()));
                    const auto inner = a.inner();
                    if (auto g = inner.get_if<l4ir::Get::Ref>()) {
                        u.kind = a.kind() == 5 ? DlUnit::Kind::negation : DlUnit::Kind::atom;
                        LOGOS_TRY(u.rel, dl_rel(*g));
                        LOGOS_TRY(u.fixed, keyed(*g, corr, frame));
                        return {};
                    }
                    if (auto m = inner.get_if<l4ir::Map::Ref>()) {
                        u.kind = DlUnit::Kind::extend;
                        LOGOS_TRY(auto xs, list(m->scalars()));
                        if (xs.size() != 1) return lower_error("a Datalog assignment of other than one value");
                        u.exprs.push_back(reframe(subst(xs[0], corr), frame));
                        return {};
                    }
                    if (auto f = inner.get_if<l4ir::FlatMap::Ref>()) {
                        u.kind = DlUnit::Kind::range;
                        LOGOS_TRY(auto xs, list(f->range()));
                        for (const auto& x: xs) u.exprs.push_back(reframe(subst(x, corr), frame));
                        return {};
                    }
                    if (auto g = inner.get_if<l4ir::Reduce::Ref>()) {
                        u.kind = DlUnit::Kind::apply;
                        for (const auto& c: corr) u.corr.push_back(reframe(c, frame));
                        const l4ir::Reduce::Ref red = *g;
                        u.sub = [this, red](const std::vector<int>& fr) { return dl_aggregate(red, fr); };
                        return {};
                    }
                    return lower_error("a Datalog literal's Apply of another kind");
                },
                [&](const auto&) -> Expected<void> { return lower_error("a Datalog literal of another kind"); }}));
            const auto ts = std::visit(overloaded{[](std::monostate) { return std::optional<logos::idl::SeqRef<int64_t>>{}; },
                                                  [](const auto& x) { return std::optional<logos::idl::SeqRef<int64_t>>(x.types()); }},
                                       ins[i].idl_v_);
            if (ts) {
                for (size_t k = 0; k < ts->size(); k++) u.types.push_back(l4::unpack((*ts)[k]));
            }
            b.units.push_back(std::move(u));
        }
        b.width = at;
        LOGOS_TRY(auto ps, list(j.preds()));
        for (const auto& e: ps) b.preds.push_back(reframe(e, frame));
        std::vector<BExprP> aft;
        for (const auto& e: after) aft.push_back(reframe(e, frame));
        return plan_dl_block(b, env_.dl, in_aggregate, aft);
    }

    // An aggregate of a body: its plan per row of the input, the frame's values its columns.
    Expected<PlanP> dl_aggregate(const l4ir::Reduce::Ref& red, const std::vector<int>& frame)
    {
        const auto body = red.input();   // get_if points into it
        auto j = body.get_if<l4ir::Join::Ref>();
        if (!j || !j->dl()) return lower_error("a Datalog aggregate not over a Datalog body");
        const auto as = red.aggs();
        if (!as || as->size() != 1) return lower_error("a Datalog aggregate of other than one function");
        LOGOS_TRY(AggSpec spec, agg((*as)[0]));
        std::vector<BExprP> after;
        if (spec.arg) after.push_back(spec.arg);
        after.insert(after.end(), spec.witnesses.begin(), spec.witnesses.end());
        LOGOS_TRY(auto d, dl_block(*j, true, after, &frame));
        if (spec.arg) spec.arg = remap(reframe(spec.arg, &frame), d.col);
        for (auto& w: spec.witnesses) w = remap(reframe(w, &frame), d.col);
        auto p = std::make_shared<Plan>();
        common(*p, red);
        p->kind = PK::aggregate;
        p->in = std::move(d.plan);
        p->aggs.push_back(std::move(spec));
        return p;
    }

    template <class T> Expected<T> object(const std::vector<T>& v, uint32_t i, const char* what)
    {
        if (i >= v.size()) return lower_error(std::format("{} {} of an environment of {}", what, i, v.size()));
        return v[i];
    }

    Expected<std::vector<BExprP>> list(logos::idl::SeqRef<l4ir::Scalar> xs)
    {
        std::vector<BExprP> r;
        r.reserve(xs.size());
        for (size_t i = 0; i < xs.size(); i++) {
            LOGOS_TRY(auto e, scalar(xs[i]));
            r.push_back(std::move(e));
        }
        return r;
    }

    Expected<std::vector<BExprP>> list(std::optional<logos::idl::SeqRef<l4ir::Scalar>> xs)
    {
        if (!xs) return std::vector<BExprP>{};
        return list(*xs);
    }

    Expected<BExprP> opt(std::optional<l4ir::Scalar::Ref> x)
    {
        if (!x) return BExprP{};
        return scalar(*x);
    }

    static std::vector<bool> bools(std::optional<std::span<const uint8_t>> b)
    {
        if (!b) return {};
        return std::vector<bool>(b->begin(), b->end());
    }

    template <class N> void common(Plan& p, const N& n)
    {
        const auto ts = n.types();
        p.types.reserve(ts.size());
        for (size_t i = 0; i < ts.size(); i++) p.types.push_back(l4::unpack(ts[i]));
        if (auto ns = n.names()) {
            p.names.reserve(ns->size());
            for (size_t i = 0; i < ns->size(); i++) p.names.emplace_back((*ns)[i]);
        }
        if (auto os = n.origins()) {
            for (size_t i = 0; i < os->size(); i++) {
                const uint64_t v = uint64_t((*os)[i]);
                p.origins.push_back(ColumnOrigin{uint32_t(v >> 16), int16_t(uint16_t(v))});
            }
        }
        p.coll_explicit = bools(n.cexp());
        if (auto u = n.used()) p.cols_used = std::make_shared<std::vector<uint8_t>>(u->begin(), u->end());
    }

    Expected<AggSpec> agg(l4ir::Agg::Ref a)
    {
        if (!a) return lower_error("an aggregate of no kind");
        AggSpec s;
        s.fn = AggFn(a.func());
        s.type = l4::unpack(a.ty());
        s.distinct = a.distinct().value_or(0);
        LOGOS_TRY(s.arg, opt(a.arg()));
        LOGOS_TRY(s.arg2, opt(a.arg2()));
        LOGOS_TRY(s.order, list(a.order()));
        s.desc = bools(a.desc());
        s.nulls_first = bools(a.nulls_first());
        LOGOS_TRY(s.filter, opt(a.filter()));
        s.json_flags = a.json_flags().value_or(0);
        LOGOS_TRY(s.raw, opt(a.raw()));
        LOGOS_TRY(s.raw2, opt(a.raw2()));
        LOGOS_TRY(s.witnesses, list(a.witnesses()));
        LOGOS_TRY(s.direct, list(a.direct()));
        return s;
    }

    Expected<PlanP> rel_body(l4ir::Rel::Ref r)
    {
        auto p = std::make_shared<Plan>();
        Plan& q = *p;   // an unplanned join's plan is the planner's: `p` then another node
        auto in = [&](l4ir::Rel::Ref x) -> Expected<PlanP> { return rel(x); };
        LOGOS_TRY_VOID(r.visit(overloaded{
            [&](const l4ir::Values::Ref& n) -> Expected<void> {
                common(q, n);
                if (n.unit()) {
                    q.kind = PK::one;
                    return {};
                }
                q.kind = PK::values;
                if (!n.rows()) return lower_error("Values without rows");
                const auto rows = *n.rows();
                q.rows.reserve(rows.size());
                for (size_t i = 0; i < rows.size(); i++) {
                    LOGOS_TRY(auto row, list(rows[i].items()));
                    q.rows.push_back(std::move(row));
                }
                return {};
            },
            [&](const l4ir::Get::Ref& n) -> Expected<void> {
                common(q, n);
                if (n.dl()) return lower_error("a Datalog relation outside a Datalog body");
                if (auto t = n.table()) {
                    q.kind = PK::scan;
                    LOGOS_TRY(q.table, object(env_.tables, *t, "table"));
                }
                else if (auto x = n.ext()) {
                    q.kind = PK::external;
                    LOGOS_TRY(q.ext, object(env_.externals, *x, "external relation"));
                }
                else if (auto w = n.work()) {
                    q.kind = PK::worktable;
                    q.cte = *w;
                }
                else {
                    return lower_error("a Get of no source");
                }
                q.pattern = n.pattern().value_or(-1);
                if (auto b = n.bind_cols()) {
                    for (size_t i = 0; i < b->size(); i++) q.bind_cols.push_back(uint32_t((*b)[i]));
                }
                LOGOS_TRY(q.exprs, list(n.keys()));
                q.index = n.index().value_or(0);
                LOGOS_TRY(q.lo, opt(n.lo()));
                LOGOS_TRY(q.hi, opt(n.hi()));
                q.lo_strict = n.strict().value_or(0) & 1;
                q.hi_strict = (n.strict().value_or(0) >> 1) & 1;
                LOGOS_TRY(q.in_items, list(n.in_items()));
                if (auto g = n.gin()) { LOGOS_TRY(q.gin, object(env_.gins, *g, "GIN read")); }
                if (auto pr = n.part()) { LOGOS_TRY(q.part, object(env_.parts, *pr, "partitioned read")); }
                return {};
            },
            [&](const l4ir::Filter::Ref& n) -> Expected<void> {
                common(q, n);
                q.kind = PK::filter;
                LOGOS_TRY(q.in, in(n.input()));
                LOGOS_TRY(q.pred, scalar(n.pred()));
                return {};
            },
            [&](const l4ir::Map::Ref& n) -> Expected<void> {
                common(q, n);
                q.kind = PK::project;
                const auto body = n.input();   // get_if points into it
                if (auto j = body.get_if<l4ir::Join::Ref>(); j && j->dl()) {
                    // P6: a Datalog rule, its head over its body.
                    LOGOS_TRY(auto head, list(n.scalars()));
                    LOGOS_TRY(auto d, dl_block(*j, false, head, nullptr));
                    q.in = std::move(d.plan);
                    for (const auto& e: head) q.exprs.push_back(remap(e, d.col));
                    return {};
                }
                LOGOS_TRY(q.in, in(n.input()));
                LOGOS_TRY(q.exprs, list(n.scalars()));
                return {};
            },
            [&](const l4ir::Join::Ref& n) -> Expected<void> {
                const auto ins = n.inputs();
                if (n.dl()) return lower_error("a Datalog body not under its head or an aggregate");
                if (n.unplanned()) {
                    // P3: the planner's.
                    if (!env_.st) return lower_error("an unplanned join without a store to plan it by");
                    std::vector<Unit> units;
                    int at = 0;
                    for (size_t i = 0; i < ins.size(); i++) {
                        LOGOS_TRY(auto u, in(ins[i]));
                        const int w = int(u->types.size());
                        units.push_back(Unit{std::move(u), at, at + w});
                        at += w;
                    }
                    const JoinKind k = JoinKind(n.kind());
                    if (n.pair() || (k != JoinKind::inner && k != JoinKind::cross)) {
                        if (units.size() != 2) return lower_error("an unplanned join of two inputs, not two");
                        LOGOS_TRY(auto cond, opt(n.pred()));
                        p = plan_outer_join(*env_.st, k, units[0].plan, units[1].plan, std::move(cond), 0, units[0].hi, at);
                        return {};
                    }
                    LOGOS_TRY(auto cs, list(n.preds()));
                    LOGOS_TRY(p, plan_block(*env_.st, std::move(units), std::move(cs), at));
                    return {};
                }
                common(q, n);
                if (ins.size() != 2) return lower_error(std::format("a planned join of {} inputs", ins.size()));
                q.kind = n.bind() ? PK::bind_join : PK::join;
                q.join = JoinKind(n.kind());
                LOGOS_TRY(q.in, in(ins[0]));
                LOGOS_TRY(q.in2, in(ins[1]));
                LOGOS_TRY(q.pred, opt(n.pred()));
                LOGOS_TRY(q.exprs, list(n.lkeys()));
                LOGOS_TRY(q.exprs2, list(n.rkeys()));
                return {};
            },
            [&](const l4ir::Reduce::Ref& n) -> Expected<void> {
                common(q, n);
                q.kind = PK::aggregate;
                LOGOS_TRY(q.in, in(n.input()));
                LOGOS_TRY(q.exprs, list(n.keys()));
                if (auto as = n.aggs()) {
                    q.aggs.reserve(as->size());
                    for (size_t i = 0; i < as->size(); i++) {
                        LOGOS_TRY(auto a, agg((*as)[i]));
                        q.aggs.push_back(std::move(a));
                    }
                }
                q.count_rows = n.count_rows().value_or(0) || counts_rows(q);
                return {};
            },
            [&](const l4ir::Distinct::Ref& n) -> Expected<void> {
                common(q, n);
                q.kind = PK::distinct;
                LOGOS_TRY(q.in, in(n.input()));
                q.ndistinct = int(n.on().value_or(0));
                LOGOS_TRY(q.exprs, list(n.keys()));
                return {};
            },
            [&](const l4ir::TopK::Ref& n) -> Expected<void> {
                common(q, n);
                LOGOS_TRY(q.in, in(n.input()));
                LOGOS_TRY(q.exprs, list(n.keys()));
                q.desc = bools(n.desc());
                q.nulls_first = bools(n.nulls_first());
                LOGOS_TRY(q.limit, opt(n.limit()));
                LOGOS_TRY(q.offset, opt(n.offset()));
                q.with_ties = n.ties().value_or(0);
                if (n.presorted() || (!q.limit && !q.offset)) {
                    q.kind = n.presorted() ? PK::limit : PK::sort;
                    return {};
                }
                // ORDER BY then LIMIT: a sort under the limit, its keys WITH TIES'.
                auto s = std::make_shared<Plan>();
                s->kind = PK::sort;
                s->types = q.types;
                s->names = q.names;
                s->in = std::move(q.in);
                s->exprs = q.exprs;
                s->desc = std::move(q.desc);
                s->nulls_first = std::move(q.nulls_first);
                q.in = std::move(s);
                q.kind = PK::limit;
                if (!q.with_ties) q.exprs.clear();
                return {};
            },
            [&](const l4ir::Window::Ref& n) -> Expected<void> {
                common(q, n);
                q.kind = PK::window;
                LOGOS_TRY(q.in, in(n.input()));
                const auto sp = n.specs();
                q.wins.reserve(sp.size());
                for (size_t i = 0; i < sp.size(); i++) {
                    auto f = sp[i];
                    if (!f) return lower_error("a window function of no kind");
                    WinSpec w;
                    w.fn = WinFn(f.func());
                    w.type = l4::unpack(f.ty());
                    LOGOS_TRY(w.args, list(f.args()));
                    if (auto a = f.agg()) { LOGOS_TRY(w.agg, agg(*a)); }
                    LOGOS_TRY(w.partition, list(f.partition()));
                    LOGOS_TRY(w.order, list(f.order()));
                    w.desc = bools(f.desc());
                    w.nulls_first = bools(f.nulls_first());
                    w.mode = FrameMode(f.mode().value_or(0));
                    w.start.kind = BoundKind(f.start().value_or(0));
                    LOGOS_TRY(w.start.n, opt(f.start_n()));
                    w.end.kind = BoundKind(f.end().value_or(uint8_t(BoundKind::current)));
                    LOGOS_TRY(w.end.n, opt(f.end_n()));
                    w.exclude = char(f.exclude().value_or(0));
                    q.wins.push_back(std::move(w));
                }
                return {};
            },
            [&](const l4ir::FlatMap::Ref& n) -> Expected<void> {
                common(q, n);
                LOGOS_TRY(q.in, in(n.input()));
                if (auto ss = n.srfs()) {
                    q.kind = PK::project_set;
                    q.srfs.reserve(ss->size());
                    for (size_t i = 0; i < ss->size(); i++) {
                        auto f = (*ss)[i];
                        if (!f) return lower_error("a set-returning function of no kind");
                        SrfCall c;
                        c.kind = SrfCall::Kind(f.kind());
                        c.type = l4::unpack(f.ty());
                        LOGOS_TRY(c.args, list(f.args()));
                        c.tsrf = f.tsrf().value_or(0);
                        c.jsrf = JsonSrf(f.jsrf().value_or(0));
                        c.jrec = f.jrec().value_or(0);
                        c.shape = f.shape().value_or(-1);
                        c.bshape = f.bshape().value_or(-1);
                        c.col = f.col().value_or(-1);
                        if (auto j = f.jtable()) { LOGOS_TRY(c.jtable, object(env_.jtables, *j, "JSON_TABLE")); }
                        if (auto u = f.ufn()) { LOGOS_TRY(c.ufn, object(env_.functions, *u, "function")); }
                        q.srfs.push_back(std::move(c));
                    }
                    return {};
                }
                q.kind = PK::range;
                LOGOS_TRY(q.exprs, list(n.range()));
                q.series = n.series().value_or(0);
                q.unnest = n.unnest().value_or(0);
                return {};
            },
            [&](const l4ir::SetOp::Ref& n) -> Expected<void> {
                common(q, n);
                const auto ins = n.inputs();
                if (ins.size() != 2) return lower_error(std::format("a set operation of {} inputs", ins.size()));
                q.kind = PK::setop;
                q.setop = SetOp(n.op());
                q.all = n.all().value_or(0);
                LOGOS_TRY(q.in, in(ins[0]));
                LOGOS_TRY(q.in2, in(ins[1]));
                return {};
            },
            [&](const l4ir::LetRec::Ref& n) -> Expected<void> {
                common(q, n);
                const auto bs = n.bindings();
                if (bs.size() != 1 || n.body()) return lower_error("a LetRec of more than one binding, or a body (Datalog's: P6)");
                auto b = bs[0];
                q.kind = PK::recursive;
                q.cte = b.work();
                q.all = b.merge() == 1;
                LOGOS_TRY(q.in, in(b.init()));
                LOGOS_TRY(q.in2, in(b.step()));
                return {};
            },
            [&](const l4ir::Apply::Ref& n) -> Expected<void> {
                common(q, n);
                q.kind = PK::lateral;
                if (auto x = n.input()) { LOGOS_TRY(q.in, in(*x)); }
                LOGOS_TRY(q.in2, in(n.inner()));
                q.join = JoinKind(n.kind());
                LOGOS_TRY(q.exprs, list(n.corr()));
                LOGOS_TRY(q.pred, opt(n.pred()));
                return {};
            }}));
        return p;
    }

    template <class N> void common(BExpr& e, const N& n, bool index = true)
    {
        e.type = l4::unpack(n.ty());
        e.fn = Fn(n.func().value_or(0));
        if (index) e.index = n.index().value_or(0);
        e.negated = n.neg().value_or(0);
        e.flag = n.flag().value_or(0);
        unpack_coll(e, n.coll().value_or(0));
        const uint64_t cp = n.cpos().value_or(0);
        e.coll_pos = uint32_t(cp);
        e.coll_pos2 = uint32_t(cp >> 32);
        if (auto k = n.key()) e.key = *k;
        if (auto k = n.name()) e.name = *k;
    }

    Expected<BExprP> scalar_body(l4ir::Scalar::Ref s)
    {
        auto p = std::make_shared<BExpr>();
        BExpr& e = *p;
        LOGOS_TRY_VOID(s.visit(overloaded{
            [&](const l4ir::Col::Ref& n) -> Expected<void> {
                common(e, n, false);
                e.kind = BK::column;
                e.index = int(n.i());
                return {};
            },
            [&](const l4ir::Outer::Ref& n) -> Expected<void> {
                common(e, n, false);
                if (n.depth().value_or(1) != 1) return lower_error("an outer column of depth > 1 (decorrelation's, not M5's)");
                e.kind = BK::outer;
                e.index = int(n.i());
                return {};
            },
            [&](const l4ir::Lit::Ref& n) -> Expected<void> {
                common(e, n);
                e.kind = BK::constant;
                LOGOS_TRY(e.val, object(env_.values, n.v(), "value"));
                return {};
            },
            [&](const l4ir::Param::Ref& n) -> Expected<void> {
                common(e, n, false);
                e.kind = BK::param;
                e.index = int(n.n());
                return {};
            },
            [&](const l4ir::Call::Ref& n) -> Expected<void> {
                common(e, n);
                e.kind = n.dl() ? BK::dl : BK::call;
                if (auto d = n.dl()) e.dl = DlFn(*d);
                LOGOS_TRY(e.args, list(n.args()));
                if (auto u = n.ufn()) { LOGOS_TRY(e.ufn, object(env_.functions, *u, "function")); }
                if (auto v = n.v()) { LOGOS_TRY(e.val, object(env_.values, *v, "value")); }
                LOGOS_TRY(e.items, list(n.items()));
                return {};
            },
            [&](const l4ir::Case::Ref& n) -> Expected<void> {
                common(e, n);
                e.kind = BK::case_;
                LOGOS_TRY(e.args, list(n.args()));
                LOGOS_TRY(e.else_, opt(n.otherwise()));
                return {};
            },
            [&](const l4ir::Cast::Ref& n) -> Expected<void> {
                common(e, n);
                e.kind = BK::cast;
                LOGOS_TRY(auto a, scalar(n.arg()));
                e.args.push_back(std::move(a));
                return {};
            },
            [&](const l4ir::Test::Ref& n) -> Expected<void> {
                common(e, n);
                static constexpr BK kinds[] = {BK::is_null, BK::is_null, BK::is_bool, BK::is_distinct, BK::in_list, BK::like, BK::any_array};
                if (n.op() < 1 || n.op() > 6) return lower_error(std::format("a Test of op {}", n.op()));
                e.kind = kinds[n.op()];
                LOGOS_TRY(e.args, list(n.args()));
                return {};
            },
            [&](const l4ir::Sub::Ref& n) -> Expected<void> {
                common(e, n);
                static constexpr BK kinds[] = {BK::exists, BK::exists, BK::scalar_sub, BK::in_sub, BK::array_sub};
                if (n.op() < 1 || n.op() > 4) return lower_error(std::format("a Sub of op {}", n.op()));
                e.kind = kinds[n.op()];
                LOGOS_TRY(e.sub, rel(n.rel()));
                LOGOS_TRY(e.args, list(n.corr()));
                LOGOS_TRY(e.lhs, opt(n.lhs()));
                LOGOS_TRY(e.items, list(n.items()));
                return {};
            },
            [&](const l4ir::Slot::Ref& n) -> Expected<void> {
                common(e, n);
                static constexpr BK kinds[] = {BK::agg, BK::agg, BK::window, BK::srf};
                if (n.of() < 1 || n.of() > 3) return lower_error(std::format("a Slot of {}", n.of()));
                e.kind = kinds[n.of()];
                return {};
            },
            [&](const l4ir::JsonExpr::Ref& n) -> Expected<void> {
                common(e, n);
                e.kind = BK::json_expr;
                LOGOS_TRY(e.args, list(n.args()));
                LOGOS_TRY(e.lhs, opt(n.lhs()));
                LOGOS_TRY(e.else_, opt(n.otherwise()));
                LOGOS_TRY(e.jspec, object(env_.jspecs, n.spec(), "JSON specification"));
                return {};
            }}));
        return p;
    }
};

// ---- plan_diff

class Differ {
public:
    std::string plan(const Plan* a, const Plan* b, const std::string& at)
    {
        if (!a || !b) return bool(a) == bool(b) ? std::string() : at + ": one of the two is null";
        if (!seen_.insert({a, b}).second) return {};
#define D(f)                                                                                                                       \
    if (!(a->f == b->f)) return at + "." #f;
        D(kind)
        D(types)
        for (size_t i = 0; i < a->types.size(); i++) {
            if (a->types[i].coll != b->types[i].coll) return std::format("{}.types[{}].coll", at, i);
        }
        D(names)
        if (a->origins.size() != b->origins.size()) return at + ".origins";
        for (size_t i = 0; i < a->origins.size(); i++) {
            if (a->origins[i].table_oid != b->origins[i].table_oid || a->origins[i].column != b->origins[i].column) {
                return std::format("{}.origins[{}]", at, i);
            }
        }
        D(coll_explicit)
        D(table)
        if (bool(a->cols_used) != bool(b->cols_used) || (a->cols_used && *a->cols_used != *b->cols_used)) return at + ".cols_used";
        D(series)
        D(unnest)
        D(desc)
        D(nulls_first)
        D(join)
        D(setop)
        D(all)
        D(with_ties)
        D(ndistinct)
        D(cte)
        D(rel)
        D(delta)
        D(mode)
        D(key_cols)
        D(take)
        D(equal)
        D(ext)
        D(pattern)
        D(bind_cols)
        D(index)
        D(lo_strict)
        D(hi_strict)
        if (auto d = gin(a->gin.get(), b->gin.get(), at + ".gin"); !d.empty()) return d;
        if (auto d = part(a->part.get(), b->part.get(), at + ".part"); !d.empty()) return d;
        D(jit)
        D(view)
        D(sign)
        D(neg_cols)
        D(count_rows)
#undef D
        auto x = [&](const BExprP& ea, const BExprP& eb, const char* f) { return expr(ea.get(), eb.get(), at + "." + f); };
        auto xs = [&](const std::vector<BExprP>& ea, const std::vector<BExprP>& eb, const std::string& f) { return exprs(ea, eb, at + "." + f); };
        std::string d;
        if (!(d = x(a->pred, b->pred, "pred")).empty()) return d;
        if (!(d = xs(a->exprs, b->exprs, "exprs")).empty()) return d;
        if (!(d = xs(a->exprs2, b->exprs2, "exprs2")).empty()) return d;
        if (a->rows.size() != b->rows.size()) return at + ".rows";
        for (size_t i = 0; i < a->rows.size(); i++) {
            if (!(d = xs(a->rows[i], b->rows[i], std::format("rows[{}]", i))).empty()) return d;
        }
        if (!(d = x(a->limit, b->limit, "limit")).empty()) return d;
        if (!(d = x(a->offset, b->offset, "offset")).empty()) return d;
        if (!(d = x(a->lo, b->lo, "lo")).empty()) return d;
        if (!(d = x(a->hi, b->hi, "hi")).empty()) return d;
        if (!(d = xs(a->in_items, b->in_items, "in_items")).empty()) return d;
        if (a->aggs.size() != b->aggs.size()) return at + ".aggs";
        for (size_t i = 0; i < a->aggs.size(); i++) {
            if (!(d = agg(a->aggs[i], b->aggs[i], std::format("{}.aggs[{}]", at, i))).empty()) return d;
        }
        if (a->wins.size() != b->wins.size()) return at + ".wins";
        for (size_t i = 0; i < a->wins.size(); i++) {
            const WinSpec &wa = a->wins[i], &wb = b->wins[i];
            const std::string w = std::format("{}.wins[{}]", at, i);
            if (wa.fn != wb.fn || !same_type(wa.type, wb.type) || wa.desc != wb.desc || wa.nulls_first != wb.nulls_first ||
                wa.mode != wb.mode || wa.start.kind != wb.start.kind || wa.end.kind != wb.end.kind || wa.exclude != wb.exclude) {
                return w;
            }
            if (!(d = exprs(wa.args, wb.args, w + ".args")).empty()) return d;
            if (!(d = agg(wa.agg, wb.agg, w + ".agg")).empty()) return d;
            if (!(d = exprs(wa.partition, wb.partition, w + ".partition")).empty()) return d;
            if (!(d = exprs(wa.order, wb.order, w + ".order")).empty()) return d;
            if (!(d = expr(wa.start.n.get(), wb.start.n.get(), w + ".start")).empty()) return d;
            if (!(d = expr(wa.end.n.get(), wb.end.n.get(), w + ".end")).empty()) return d;
        }
        if (a->srfs.size() != b->srfs.size()) return at + ".srfs";
        for (size_t i = 0; i < a->srfs.size(); i++) {
            const SrfCall &sa = a->srfs[i], &sb = b->srfs[i];
            const std::string s = std::format("{}.srfs[{}]", at, i);
            if (sa.kind != sb.kind || sa.tsrf != sb.tsrf || sa.jsrf != sb.jsrf || sa.jrec != sb.jrec || sa.shape != sb.shape ||
                sa.bshape != sb.bshape || sa.col != sb.col || sa.jtable != sb.jtable || sa.ufn != sb.ufn || !same_type(sa.type, sb.type)) {
                return s;
            }
            if (!(d = exprs(sa.args, sb.args, s + ".args")).empty()) return d;
        }
        if (!(d = plan(a->in.get(), b->in.get(), at + ".in")).empty()) return d;
        return plan(a->in2.get(), b->in2.get(), at + ".in2");
    }

private:
    std::set<std::pair<const void*, const void*>> seen_;

    // A key with its subqueries' plans' addresses ("s0x..."; set_key's) left out: a plan
    // planned again has its subqueries' plans anew (they are compared under `.sub`).
    static std::string unpointed(const std::string& k)
    {
        std::string r;
        r.reserve(k.size());
        for (size_t i = 0; i < k.size(); i++) {
            r += k[i];
            if (k[i] == 's' && i + 2 < k.size() && k[i + 1] == '0' && k[i + 2] == 'x') {
                i += 3;
                while (i < k.size() && std::isxdigit(uint8_t(k[i]))) i++;
                i--;
            }
        }
        return r;
    }

    // The planner's reads, made again when a join is planned again: by their contents.
    std::string gin(const GinRead* a, const GinRead* b, const std::string& at)
    {
        if (!a || !b) return bool(a) == bool(b) ? std::string() : at + ": one of the two is null";
        if (a->ctr != b->ctr || a->opclass != b->opclass || a->strategy != b->strategy || a->col != b->col || a->index != b->index) return at;
        return expr(a->query.get(), b->query.get(), at + ".query");
    }

    std::string index_read(const IndexRead& a, const IndexRead& b, const std::string& at)
    {
        if (a.ctr != b.ctr || a.cols != b.cols || a.lo_strict != b.lo_strict || a.hi_strict != b.hi_strict || a.est != b.est) return at;
        std::string d;
        if (!(d = exprs(a.vals, b.vals, at + ".vals")).empty()) return d;
        if (!(d = expr(a.lo.get(), b.lo.get(), at + ".lo")).empty()) return d;
        if (!(d = expr(a.hi.get(), b.hi.get(), at + ".hi")).empty()) return d;
        return exprs(a.in_items, b.in_items, at + ".in_items");
    }

    std::string bounds(const std::vector<ColumnBound>& a, const std::vector<ColumnBound>& b, const std::string& at)
    {
        if (a.size() != b.size()) return at;
        for (size_t i = 0; i < a.size(); i++) {
            const std::string bi = std::format("{}[{}]", at, i);
            if (a[i].col != b[i].col || a[i].op != b[i].op) return bi;
            if (auto d = expr(a[i].val.get(), b[i].val.get(), bi + ".val"); !d.empty()) return d;
            if (auto d = exprs(a[i].items, b[i].items, bi + ".items"); !d.empty()) return d;
        }
        return {};
    }

    std::string part(const PartRead* a, const PartRead* b, const std::string& at)
    {
        if (!a || !b) return bool(a) == bool(b) ? std::string() : at + ": one of the two is null";
        if (a->tree != b->tree || a->node != b->node || a->first != b->first || a->est != b->est || a->joined != b->joined ||
            a->ix_joined != b->ix_joined || a->indexed != b->indexed || a->leaves.size() != b->leaves.size() || a->eqs.size() != b->eqs.size()) {
            return at;
        }
        for (size_t i = 0; i < a->leaves.size(); i++) {
            const std::string li = std::format("{}.leaves[{}]", at, i);
            if (a->leaves[i].tag != b->leaves[i].tag || a->leaves[i].table != b->leaves[i].table) return li;
            if (auto d = index_read(a->leaves[i].ix, b->leaves[i].ix, li + ".ix"); !d.empty()) return d;
        }
        for (size_t i = 0; i < a->eqs.size(); i++) {
            if (a->eqs[i].first != b->eqs[i].first) return std::format("{}.eqs[{}]", at, i);
            if (auto d = expr(a->eqs[i].second.get(), b->eqs[i].second.get(), std::format("{}.eqs[{}]", at, i)); !d.empty()) return d;
        }
        return bounds(a->ranges, b->ranges, at + ".ranges");
    }

    static bool same_type(const SqlType& a, const SqlType& b) { return a == b && a.coll == b.coll; }

    static bool same_value(const Value& a, const Value& b)
    {
        return a.type == b.type && a.null == b.null && a.s.data() == b.s.data() && a.s.size() == b.s.size() &&
               std::memcmp(&a.n, &b.n, sizeof(a.n)) == 0;
    }

    std::string exprs(const std::vector<BExprP>& a, const std::vector<BExprP>& b, const std::string& at)
    {
        if (a.size() != b.size()) return std::format("{}: {} and {} expressions", at, a.size(), b.size());
        for (size_t i = 0; i < a.size(); i++) {
            if (auto d = expr(a[i].get(), b[i].get(), std::format("{}[{}]", at, i)); !d.empty()) return d;
        }
        return {};
    }

    std::string agg(const AggSpec& a, const AggSpec& b, const std::string& at)
    {
        if (a.fn != b.fn || a.distinct != b.distinct || a.desc != b.desc || a.nulls_first != b.nulls_first || !same_type(a.type, b.type) ||
            a.json_flags != b.json_flags) {
            return at;
        }
        std::string d;
        if (!(d = expr(a.arg.get(), b.arg.get(), at + ".arg")).empty()) return d;
        if (!(d = expr(a.arg2.get(), b.arg2.get(), at + ".arg2")).empty()) return d;
        if (!(d = exprs(a.order, b.order, at + ".order")).empty()) return d;
        if (!(d = expr(a.filter.get(), b.filter.get(), at + ".filter")).empty()) return d;
        if (!(d = expr(a.raw.get(), b.raw.get(), at + ".raw")).empty()) return d;
        if (!(d = expr(a.raw2.get(), b.raw2.get(), at + ".raw2")).empty()) return d;
        if (!(d = exprs(a.witnesses, b.witnesses, at + ".witnesses")).empty()) return d;
        return exprs(a.direct, b.direct, at + ".direct");
    }

    std::string expr(const BExpr* a, const BExpr* b, const std::string& at)
    {
        if (!a || !b) return bool(a) == bool(b) ? std::string() : at + ": one of the two is null";
        if (!seen_.insert({a, b}).second) return {};
#define D(f)                                                                                                                       \
    if (!(a->f == b->f)) return at + "." #f;
        D(kind)
        D(index)
        D(fn)
        D(dl)
        D(negated)
        D(flag)
        D(coll_how)
        D(coll_set)
        D(coll)
        D(coll_a)
        D(coll_b)
        D(coll_pos)
        D(coll_pos2)
        if (a->key != b->key && unpointed(a->key) != unpointed(b->key)) return at + ".key";
        D(name)
        D(jspec)
        D(ufn)
#undef D
        if (!same_type(a->type, b->type)) return at + ".type";
        if (!same_value(a->val, b->val)) return at + ".val";
        std::string d;
        if (!(d = exprs(a->args, b->args, at + ".args")).empty()) return d;
        if (!(d = expr(a->else_.get(), b->else_.get(), at + ".else_")).empty()) return d;
        if (!(d = expr(a->lhs.get(), b->lhs.get(), at + ".lhs")).empty()) return d;
        if (!(d = exprs(a->items, b->items, at + ".items")).empty()) return d;
        return plan(a->sub.get(), b->sub.get(), at + ".sub");
    }
};

}   // namespace

std::string RowEnv::value_text(uint32_t v) const
{
    if (v >= values.size()) return std::format("v{}?", v);
    auto t = format(values[v]);
    return t ? "'" + *t + "'" : std::string("NULL");
}

std::string RowEnv::table_name(uint32_t t) const
{
    if (t >= tables.size() || !tables[t]) return std::format("t{}?", t);
    return tables[t]->name;
}

struct Lowering::Impl {
    Lowerer l;
};

Lowering::Lowering(const RowEnv& env): impl_(new Impl{Lowerer(env)}) {}
Lowering::~Lowering() = default;
Expected<BExprP> Lowering::scalar(l4ir::Scalar::Ref s) { return impl_->l.scalar(s); }
Expected<PlanP> Lowering::rel(l4ir::Rel::Ref r) { return impl_->l.rel(r); }
bool Lowering::lowered(const void* node) const { return impl_->l.lowered(node); }
void Lowering::each_scalar(const std::function<void(const void*, const BExprP&)>& f) const { impl_->l.each_scalar(f); }

struct ScalarLift::Impl {
    Lifter l;
};

ScalarLift::ScalarLift(lw::WritCtr& doc, RowEnv& env): impl_(new Impl{Lifter(doc, env, nullptr)}) {}
ScalarLift::~ScalarLift() = default;

Expected<l4ir::Scalar> ScalarLift::operator()(const BExpr& e)
{
    return impl_->l.scalar(e);
}

Expected<lw::WritCtr> lift(const Plan& p, RowEnv& env, const BlockLog* logical)
{
    LOGOS_TRY(auto doc, lw::WritCtr::make(1024));
    Lifter l(doc, env, logical);
    LOGOS_TRY(auto body, l.rel(p));
    LOGOS_TRY(auto r, l4ir::Result::make(doc));
    LOGOS_TRY_VOID(r.set_body(body));
    doc.set_root(r.idl_map_.to_anyval());
    return doc;
}

Expected<PlanP> lower(const lw::WritCtr& doc, const RowEnv& env)
{
    auto r = l4ir::Result::Ref::view(doc.root_object());
    if (!r || !*r) return lower_error("the document's root is no Result");
    if (r->keys() || r->limit() || r->offset() || r->locking()) return lower_error("a Result's envelope (P4)");
    Lowerer l(env);
    return l.rel(r->body());
}

std::string plan_diff(const Plan& a, const Plan& b)
{
    Differ d;
    return d.plan(&a, &b, "plan");
}

Expected<void> verify_l4(const lw::WritCtr& doc)
{
    auto r = l4ir::Result::Ref::view(doc.root_object());
    if (!r) return sql_error("XX000", "L4: the document's root is no Result");
    return l4::verify(*r);
}

std::string l4_text(const lw::WritCtr& doc, const RowEnv& env)
{
    auto r = l4ir::Result::Ref::view(doc.root_object());
    if (!r) return "?\n";
    l4::Names n;
    n.value = [&](uint32_t v) { return env.value_text(v); };
    n.table = [&](uint32_t t) { return env.table_name(t); };
    return l4::print(*r, n);
}

}   // namespace memoria::sql
