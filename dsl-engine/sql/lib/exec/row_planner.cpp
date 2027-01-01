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

// The row engine's planner (docs/sql-l4-design.md, P3): access paths and join order, as the
// binder chose them before M5 (from.cpp's from_clause and from_item), unchanged.

#include "row_planner.hpp"
#include "../analyze/internal.hpp"
#include "compile.hpp"
#include "gin.hpp"

namespace memoria::sql {

namespace {

// The planner's own (the binder's is make::filter, which S3 makes an L4 node).
PlanP filter(PlanP in, BExprP pred)
{
    auto p = std::make_shared<Plan>();
    p->kind = PK::filter;
    p->types = in->types;
    p->names = in->names;
    p->in = std::move(in);
    p->pred = std::move(pred);
    return p;
}

}   // namespace

BExprP column_at(int slot, SqlType t)
{
    auto e = std::make_shared<BExpr>();
    e->kind = BK::column;
    e->type = t;
    e->index = slot;
    set_key(*e);
    return e;
}

const BExpr* plain_column(const BExprP& e) noexcept
{
    if (e->kind == BK::column) return e.get();
    if (e->kind != BK::cast || e->args[0]->kind != BK::column) return nullptr;
    const TypeId from = e->args[0]->type.id, to = e->type.id;
    const bool wider = to == TypeId::int8   ? from == TypeId::int4 || from == TypeId::int2
                       : to == TypeId::int4 ? from == TypeId::int2
                                            : to == TypeId::text && from == TypeId::varchar;
    return wider ? e->args[0].get() : nullptr;
}

// ---- V-f: what a plan is asked for

bool reads_frame(const BExprP& e)
{
    if (!e) return false;
    if (e->kind == BK::outer) return true;
    const auto any = [](const std::vector<BExprP>& v) { return std::ranges::any_of(v, [](const BExprP& x) { return reads_frame(x); }); };
    return any(e->args) || any(e->items) || reads_frame(e->lhs) || reads_frame(e->else_);     // a subquery's plan has a frame of its own
}

namespace {

// Whether `f` is true of one of the expressions of a node, not of those of its inputs.
template <class F>
bool any_own(const std::vector<BExprP>& v, F& f)
{
    return std::ranges::any_of(v, [&](const BExprP& e) { return e && f(e); });
}

template <class F>
bool any_own(const AggSpec& a, F& f)
{
    for (const auto* e: {&a.arg, &a.arg2, &a.filter, &a.raw, &a.raw2}) {
        if (*e && f(*e)) return true;
    }
    return any_own(a.order, f) || any_own(a.witnesses, f) || any_own(a.direct, f);
}

template <class F>
bool any_own(const Plan& p, F f)
{
    for (const auto* v: {&p.exprs, &p.exprs2, &p.in_items}) {
        if (any_own(*v, f)) return true;
    }
    for (const auto* e: {&p.pred, &p.limit, &p.offset, &p.lo, &p.hi}) {
        if (*e && f(*e)) return true;
    }
    if (std::ranges::any_of(p.rows, [&](const auto& row) { return any_own(row, f); })) return true;
    if (std::ranges::any_of(p.aggs, [&](const AggSpec& a) { return any_own(a, f); })) return true;
    for (const auto& w: p.wins) {
        if (any_own(w.args, f) || any_own(w.partition, f) || any_own(w.order, f) || any_own(w.agg, f)) return true;
        if ((w.start.n && f(w.start.n)) || (w.end.n && f(w.end.n))) return true;
    }
    if (std::ranges::any_of(p.srfs, [&](const SrfCall& s) { return any_own(s.args, f); })) return true;
    if (p.part && std::ranges::any_of(p.part->eqs, [&](const auto& e) { return e.second && f(e.second); })) return true;
    return p.keyed && any_own(p.keyed->vals, f);
}

}   // namespace

bool reads_frame(const Plan& p)
{
    if (any_own(p, [](const BExprP& e) { return reads_frame(e); })) return true;
    if (p.in && reads_frame(*p.in)) return true;
    // The right side of these is run in a frame of its own.
    return p.in2 && p.kind != PK::lateral && p.kind != PK::apply && reads_frame(*p.in2);
}

namespace {

// Whether each run of `p` in one statement gives the same rows: it reads neither a frame (`framed`: but for the one that it
// is given) nor a recursion's rows (but those of `of`), and nothing of it is volatile.
bool same_rows(const Plan& p, bool framed, const RecursionSpec* of)
{
    switch (p.kind) {
        case PK::kept: return (framed || !p.keyed || p.keyed->keys.empty()) && (p.all || same_rows(*p.inputs[0], false, of));
        case PK::one: case PK::values: case PK::range: case PK::scan: case PK::filter: case PK::project: case PK::extend: case PK::sort: case PK::distinct:
        case PK::aggregate: case PK::window: case PK::limit: case PK::join: case PK::bind_join: case PK::setop: case PK::lateral: break;
        case PK::program: return true;            // it runs once
        case PK::relation: case PK::lookup: if (p.inputs.empty() && p.recursion.get() != of) return false; break;       // of a recursion that is done, not of one that runs
        default: return false;
    }
    if (any_own(p, [&](const BExprP& e) { return (!framed && reads_frame(e)) || !steady_expr(e); })) return false;
    return (!p.in || same_rows(*p.in, framed, of)) && (!p.in2 || same_rows(*p.in2, framed || p.kind == PK::lateral, of));
}

// Whether a join's hash table is the same: of the same rows, by the same keys.
bool same_build(const Plan& join)
{
    return same_each_run(*join.in2) && std::ranges::none_of(join.exprs2, [](const BExprP& e) { return reads_frame(e) || !steady_expr(e); });
}

bool reads_recursion(const Plan& p)
{
    return p.kind == PK::worktable || (p.kind == PK::relation && p.inputs.empty()) || (p.in && reads_recursion(*p.in)) || (p.in2 && reads_recursion(*p.in2));
}

bool found_by(const Plan& p, const std::function<bool(const BExprP&)>& by)
{
    switch (p.kind) {
        case PK::one: case PK::values: case PK::range: return true;
        case PK::scan:
            if (p.part) {
                return std::ranges::all_of(p.part->leaves, [](const PartLeafRead& l) { return l.ix.ctr != 0; }) &&
                       std::ranges::any_of(p.part->eqs, [&](const auto& e) { return by(e.second); });
            }
            return p.index && !p.gin && std::ranges::any_of(p.exprs, by);
        case PK::relation: return std::ranges::any_of(p.exprs, by);
        case PK::filter: case PK::project: case PK::sort: case PK::distinct: case PK::aggregate: case PK::project_set: case PK::window: case PK::limit:
        case PK::bind_join: case PK::lateral: case PK::apply:
            return p.in && found_by(*p.in, by);
        case PK::setop: case PK::join: return found_by(*p.in, by) && found_by(*p.in2, by);
        case PK::recursive: return found_by(*p.in, by);         // the others come from these
        default: return false;
    }
}

}   // namespace

bool found_by_frame(const Plan& p)
{
    return found_by(p, [](const BExprP& e) { return reads_frame(e); });
}

bool found_by(const Plan& p, const std::vector<Want>& wants)
{
    return found_by(p, [&](const BExprP& e) { return std::ranges::any_of(wants, [&](const Want& w) { return w.equal() && w.val->key == e->key; }); });
}

bool same_each_run(const Plan& p, const RecursionSpec* of) { return same_rows(p, false, of); }

int64_t plan_rows(StoreAccess& st, const Plan& p)
{
    if (p.kind == PK::kept && p.reads >= 0) return p.reads;
    int64_t n = p.kind == PK::scan && p.table ? table_rows(st, *p.table) : 0;
    if (p.in) n += plan_rows(st, *p.in);
    if (p.in2) n += plan_rows(st, *p.in2);
    for (const auto& in: p.inputs) n += plan_rows(st, *in);
    return n;
}

// ---- where conditions are computed (docs/sql-plan-conditions-design.md)

namespace {

bool subquery(const BExpr& e) noexcept { return e.kind == BK::exists || e.kind == BK::scalar_sub || e.kind == BK::in_sub || e.kind == BK::array_sub; }

// Whether an expression that reads no row has one value for a run of its plan: a steady one, subqueries in it too (the
// result of one is kept, by the values it is given).
bool settled(const BExprP& e)
{
    if (!e || steady_expr(e)) return true;
    const auto all = [](const std::vector<BExprP>& v) { return std::ranges::all_of(v, [](const BExprP& x) { return settled(x); }); };
    if (!all(e->args) || !all(e->items) || !settled(e->lhs) || !settled(e->else_)) return false;
    if (subquery(*e)) return true;
    // Its own function, over values.
    auto own = std::make_shared<BExpr>(*e);
    own->args.clear();
    own->items.clear();
    own->lhs = own->else_ = nullptr;
    return steady_expr(own);
}

bool within(const std::vector<int>& slots, int lo, int hi) { return std::ranges::all_of(slots, [&](int x) { return x >= lo && x < hi; }); }

// Whether `e` is NULL where the slots [lo, hi) are.
bool null_with(const BExprP& e, int lo, int hi)
{
    if (!e) return false;
    const auto any = [&] { return std::ranges::any_of(e->args, [&](const BExprP& x) { return null_with(x, lo, hi); }); };
    switch (e->kind) {
        case BK::column: return e->index >= lo && e->index < hi;
        case BK::cast: return any();
        case BK::call:
            switch (e->fn) {
                case Fn::add: case Fn::sub: case Fn::mul: case Fn::div: case Fn::mod: case Fn::pow: case Fn::neg:
                case Fn::eq: case Fn::ne: case Fn::lt: case Fn::le: case Fn::gt: case Fn::ge: case Fn::not_:
                case Fn::abs: case Fn::length: case Fn::char_length: case Fn::lower: case Fn::upper: case Fn::round: case Fn::trunc:
                case Fn::ceil: case Fn::floor: case Fn::sign: case Fn::mod_fn:
                case Fn::date_pli: case Fn::date_mii: case Fn::date_mi: case Fn::ts_pl_iv: case Fn::ts_mi_iv: case Fn::ts_mi:
                    return any();
                default: return false;
            }
        case BK::in_list: return !e->args.empty() && null_with(e->args[0], lo, hi);
        default: return false;
    }
}

}   // namespace

bool refuses_nulls(const BExprP& cond, int lo, int hi)
{
    if (!cond) return false;
    if (cond->kind == BK::call && cond->fn == Fn::and_) return std::ranges::any_of(cond->args, [&](const BExprP& x) { return refuses_nulls(x, lo, hi); });
    if (cond->kind == BK::call && cond->fn == Fn::or_) return std::ranges::all_of(cond->args, [&](const BExprP& x) { return refuses_nulls(x, lo, hi); });
    if (cond->kind == BK::is_null && cond->negated) return !cond->args.empty() && null_with(cond->args[0], lo, hi);
    return null_with(cond, lo, hi);
}

bool moves_to(const BExprP& cond, int lo, int hi)
{
    std::vector<int> slots;
    slots_of(*cond, slots);
    return !slots.empty() && within(slots, lo, hi) && steady_expr(cond);
}

PlanP filtered(PlanP in, const std::vector<BExprP>& conds)
{
    return conds.empty() ? in : filter(std::move(in), and_all(conds));
}

namespace {

// `conds` that read no row, before `in`.
PlanP filtered_once(PlanP in, const std::vector<BExprP>& conds)
{
    if (conds.empty()) return in;
    auto p = filter(std::move(in), and_all(conds));
    p->once = true;
    return p;
}

// A plan's rows, estimated; 1000: it does not say.
int64_t rows_of(StoreAccess& st, const Plan& p)
{
    if (p.est >= 0) return p.est;
    switch (p.kind) {
        case PK::one: return 1;
        case PK::values: return std::max<int64_t>(1, int64_t(p.rows.size()));
        case PK::scan: return p.table && !p.index && !p.part ? table_rows(st, *p.table) : 1000;
        case PK::kept: return rows_of(st, *p.inputs[0]);
        case PK::filter: case PK::project: return p.in->kind == PK::scan || p.in->est >= 0 || p.in->kind == PK::filter ? rows_of(st, *p.in) : 1000;
        default: return 1000;
    }
}

}   // namespace

void wants_of(const BExprP& pred, int lo, int hi, std::vector<Want>& out)
{
    std::vector<BExprP> cs;
    conjuncts_of(pred, cs);
    for (const BExprP& c: cs) {
        // G15b: a nondeterministic collation's equality is not the bytes'.
        if (collate_nondeterministic(c->coll)) continue;
        if (c->kind == BK::in_list || (c->kind == BK::call && (c->fn == Fn::lt || c->fn == Fn::le || c->fn == Fn::gt || c->fn == Fn::ge))) {
            for (const auto& b: column_ranges(c)) {
                if (int(b.col) < lo || int(b.col) >= hi || reads_frame(c) || !steady_expr(c)) continue;
                const size_t side = plain_column(c->args[0]) && plain_column(c->args[0])->index == int(b.col) ? 0 : 1;
                out.push_back(want_at(Want{0, c, {}, side}, b.col - uint32_t(lo), plain_column(c->args[side])->type));
            }
            continue;
        }
        if (c->kind != BK::call || c->fn != Fn::eq) continue;
        for (const size_t side: {0, 1}) {
            const BExpr* const col = plain_column(c->args[side]);
            const BExprP& val = c->args[1 - side];
            if (!col || col->index < lo || col->index >= hi) continue;
            std::vector<int> slots;
            slots_of(*val, slots);
            if (!slots.empty() || !key_compatible(col->type, val->type) || !steady_expr(val)) continue;
            out.push_back(want_at(Want{0, c, val, side}, uint32_t(col->index - lo), col->type));
            break;
        }
    }
}

Want want_at(const Want& w, uint32_t col, SqlType type)
{
    auto is = std::make_shared<BExpr>(*w.cond);
    is->args[w.side] = column_at(int(col), type);
    set_key(*is);
    return Want{col, std::move(is), w.val, w.side};
}

Want want_of_frame(uint32_t col, SqlType type, uint32_t i, SqlType value)
{
    auto v = std::make_shared<BExpr>();
    v->kind = BK::outer;
    v->type = value;
    v->index = int(i);
    set_key(*v);
    auto eq = std::make_shared<BExpr>();
    eq->kind = BK::call;
    eq->fn = Fn::eq;
    eq->type = SqlType{TypeId::boolean};
    eq->args = {column_at(int(col), type), v};
    set_key(*eq);
    return Want{col, std::move(eq), std::move(v), 0};
}

bool is_lateral_unit(const PlanP& p)
{
    return p && p->kind == PK::lateral && !p->in;
}

// A LATERAL unit joined to `in` (null: alone), its frame's values remapped to in's row.
PlanP lateral_join(const PlanP& unit, PlanP in, const std::vector<int>& map, JoinKind join)
{
    if (!in) {
        in = std::make_shared<Plan>();
        in->kind = PK::one;
    }
    auto j = std::make_shared<Plan>();
    j->kind = PK::lateral;
    j->join = join;
    j->in = in;
    j->in2 = unit->in2;
    for (const auto& e: unit->exprs) j->exprs.push_back(remap(e, map));
    j->types = in->types;
    j->types.insert(j->types.end(), unit->types.begin(), unit->types.end());
    j->names = in->names;
    j->names.insert(j->names.end(), unit->names.begin(), unit->names.end());
    return j;
}

// A LATERAL unit read by its groups, joined to `in`.
PlanP grouped_join(const Groups& g, const Plan& unit, PlanP in, const std::vector<int>& map)
{
    const size_t w = in->types.size(), keys = g.vals.size();
    auto j = std::make_shared<Plan>();
    j->kind = PK::join;
    j->join = JoinKind::left;
    j->in = in;
    j->in2 = g.rows;
    for (size_t i = 0; i < keys; i++) {
        j->exprs.push_back(remap(g.vals[i], map));
        j->exprs2.push_back(column_at(int(i), g.rows->types[i]));
    }
    j->keep_build = same_build(*j);
    j->types = in->types;
    j->types.append_range(g.rows->types);
    j->names = in->names;
    j->names.append_range(g.rows->names);
    auto p = std::make_shared<Plan>();
    p->kind = PK::project;
    p->types = in->types;
    p->types.append_range(unit.types);
    p->names = in->names;
    p->names.append_range(unit.names);
    for (size_t i = 0; i < w; i++) p->exprs.push_back(column_at(int(i), in->types[i]));
    for (size_t i = 0; i < unit.types.size(); i++) {
        BExprP x = column_at(int(w + keys + i), g.rows->types[keys + i]);
        if (g.none[i]->kind != BK::constant || !g.none[i]->val.null) {
            auto c = std::make_shared<BExpr>();
            c->kind = BK::call;
            c->fn = Fn::coalesce;
            c->type = unit.types[i];
            c->args = {std::move(x), g.none[i]};
            set_key(*c);
            x = std::move(c);
        }
        p->exprs.push_back(std::move(x));
    }
    p->in = std::move(j);
    return p;
}

bool counts_rows(const Plan& p)
{
    return p.kind == PK::aggregate && p.exprs.empty() && !p.aggs.empty() && p.in->kind == PK::scan && p.in->table && !p.in->index && !p.in->gin
           && !p.in->part && std::ranges::all_of(p.aggs, [](const AggSpec& s) { return s.fn == AggFn::count_star && !s.filter; });
}

bool by_key(const BExpr& e) { return e.kind == BK::call && e.fn == Fn::eq && !collate_nondeterministic(e.coll); }

bool key_compatible(SqlType col, SqlType val)
{
    const auto of_text = [](TypeId t) { return t == TypeId::text || t == TypeId::varchar; };
    return col.id == val.id || (is_integer(col.id) && is_integer(val.id)) || (of_text(col.id) && of_text(val.id));
}

// A conjunct a GIN index reads for (G3): `col op x`, `col` an indexed column of the
// table (its slots `of_table`'s, `lo` its first), `x` over no slot; nothing else.
std::shared_ptr<const GinRead> gin_read(const BExpr& e, const std::vector<GinIndex>& gins, const std::function<bool(int)>& of_table, int lo)
{
    if (e.kind != BK::call && e.kind != BK::like) return nullptr;
    BExprP col, val;
    std::optional<GinStrategy> st;
    if (e.fn == Fn::json_fn && e.args.size() == 3 && e.args[0]->kind == BK::constant) {
        const auto f = JsonFn(e.args[0]->val.i);
        st = f == JsonFn::contains ? std::optional(GinStrategy::contains)
             : f == JsonFn::exists ? std::optional(GinStrategy::exists)
             : f == JsonFn::exists_any ? std::optional(GinStrategy::exists_any)
             : f == JsonFn::exists_all ? std::optional(GinStrategy::exists_all)
             : f == JsonFn::path_exists ? std::optional(GinStrategy::path_exists)
             : f == JsonFn::path_match ? std::optional(GinStrategy::path_match) : std::nullopt;
        col = e.args[1];
        val = e.args[2];
    }
    else if (e.fn == Fn::array_contains && e.args.size() == 2) {
        st = GinStrategy::contains;
        col = e.args[0];
        val = e.args[1];
    }
    else if ((e.fn == Fn::array_overlap || e.fn == Fn::eq) && e.args.size() == 2 && e.args[0]->type.id == TypeId::array) {
        st = e.fn == Fn::eq ? GinStrategy::equal : GinStrategy::overlap;
        col = e.args[0];
        val = e.args[1];
        if (col->kind != BK::column) std::swap(col, val);
    }
    else if (e.args.size() == 2 && (e.fn == Fn::trgm_similarity_op || e.fn == Fn::trgm_word_similarity_op
                                    || e.fn == Fn::trgm_word_similarity_commutator_op || e.fn == Fn::trgm_strict_word_similarity_op
                                    || e.fn == Fn::trgm_strict_word_similarity_commutator_op)) {
        // R2 (docs/sql-fts-extensions-design.md): pg_trgm's operators; `x <% col`
        // is `col %> x`, `%` either way round.
        const bool word = e.fn == Fn::trgm_word_similarity_op || e.fn == Fn::trgm_word_similarity_commutator_op;
        const bool strict = e.fn == Fn::trgm_strict_word_similarity_op || e.fn == Fn::trgm_strict_word_similarity_commutator_op;
        st = word ? GinStrategy::word_similarity : strict ? GinStrategy::strict_word_similarity : GinStrategy::similarity;
        const bool col_right = e.fn == Fn::trgm_word_similarity_op || e.fn == Fn::trgm_strict_word_similarity_op;
        col = e.args[col_right ? 1 : 0];
        val = e.args[col_right ? 0 : 1];
        if (e.fn == Fn::trgm_similarity_op && col->kind != BK::column) std::swap(col, val);
    }
    else if (e.fn == Fn::eq && e.args.size() == 2 && is_string(e.args[0]->type.id) && is_string(e.args[1]->type.id)) {
        st = GinStrategy::equal;   // R2: a text's = by gin_trgm_ops
        col = e.args[0];
        val = e.args[1];
        if (col->kind != BK::column) std::swap(col, val);
    }
    if (e.fn == Fn::ts_fn && e.args.size() == 3 && e.args[0]->kind == BK::constant) {
        // FTS4: tsvector @@ tsquery either way round (tsvector_ops); a tsquery's
        // col @> x, x <@ col (tsquery_ops' contains), col <@ x, x @> col (contained).
        const auto name = tsearch::signatures()[size_t(e.args[0]->val.i)].name;
        const bool first = e.args[1]->kind == BK::column;
        if (name == "ts_match_vq" || name == "ts_match_qv") {
            st = GinStrategy::ts_match;
            col = e.args[name == "ts_match_vq" ? 1 : 2];
            val = e.args[name == "ts_match_vq" ? 2 : 1];
        }
        else if (name == "tsq_mcontains" || name == "tsq_mcontained") {
            col = e.args[first ? 1 : 2];
            val = e.args[first ? 2 : 1];
            st = (name == "tsq_mcontains") == first ? GinStrategy::contains : GinStrategy::contained;
        }
    }
    if ((e.fn == Fn::regex || e.fn == Fn::regex_i) && e.kind == BK::call && e.args.size() == 2) {
        // R2b: col ~ x, col ~* x (gin_trgm_ops).
        st = e.fn == Fn::regex ? GinStrategy::regex : GinStrategy::iregex;
        col = e.args[0];
        val = e.args[1];
    }
    if (e.kind == BK::like && !e.negated && e.args.size() == 2) {
        // R2: LIKE, ILIKE (no ESCAPE: the pattern's escape is the backslash).
        st = e.flag ? GinStrategy::ilike : GinStrategy::like;
        col = e.args[0];
        val = e.args[1];
    }
    // R2: a varchar column as text (binary-coercible, PostgreSQL's): the column.
    if (st && col && col->kind == BK::cast && col->args.size() == 1 && col->args[0]->kind == BK::column
        && is_string(col->type.id) && col->type.id != TypeId::bpchar && col->args[0]->type.id == TypeId::varchar) {
        col = col->args[0];
    }
    if (!st || !col) return nullptr;
    std::vector<int> vs;
    slots_of(*val, vs);
    if (!vs.empty()) return nullptr;
    // FTS4: an expression of the table's columns an index's expression
    // (to_tsvector('english', body)): its key with the table's slots as the
    // index's (bound over the table alone).
    std::string expr_key;
    if (col->kind != BK::column) {
        std::vector<int> cs;
        slots_of(*col, cs);
        if (cs.empty() || !std::ranges::all_of(cs, of_table)) return nullptr;
        if (std::ranges::none_of(gins, [](const GinIndex& g) { return g.ix != nullptr; })) return nullptr;
        std::vector<int> map(size_t(*std::ranges::max_element(cs)) + 1, -1);
        for (int c: cs) map[size_t(c)] = c - lo;
        expr_key = key_text(*remap(col, map));
    }
    else if (!of_table(col->index)) {
        return nullptr;
    }
    const int local = col->kind == BK::column ? col->index - lo : -1;
    for (const auto& g: gins) {
        if (!gin_supports(GinOpclass(g.opclass), *st)) continue;
        if (local >= 0 ? g.col != local : (!g.ix || g.expr_key != expr_key)) continue;
        auto r = std::make_shared<GinRead>();
        r->ctr = g.ctr;
        r->opclass = g.opclass;
        r->strategy = uint8_t(*st);
        r->col = uint32_t(local);
        r->query = val;
        r->index = g.name;
        return r;
    }
    return nullptr;
}

IndexRead choose_index(StoreAccess& st, const Table& t, const std::vector<std::pair<uint32_t, BExprP>>& eqs, size_t need_from,
                       const std::vector<ColumnBound>& ranges)
{
    const int64_t rows = std::max<int64_t>(1, t.size_hint - 1);
    IndexRead best;
    for (const auto& [ctr, cols]: st.catalog().indexes_of(t)) {
        IndexRead ch;
        ch.ctr = ctr;
        bool needed = need_from >= eqs.size();
        for (int c: cols) {
            size_t at = eqs.size();
            for (size_t i = 0; i < eqs.size(); i++) {
                if (eqs[i].first == uint32_t(c)) {
                    at = i;
                    break;
                }
            }
            if (at == eqs.size()) break;
            needed = needed || at >= need_from;
            ch.cols.push_back(uint32_t(c));
            ch.vals.push_back(eqs[at].second);
        }
        if (!needed) continue;
        bool unique = false;
        for (const auto& k: t.uniques) unique = unique || (k.ctr == ctr && k.cols.size() == ch.cols.size());
        ch.est = unique ? 1 : ch.cols.empty() ? rows : std::max<int64_t>(1, rows / int64_t(10 * ch.cols.size()));
        // The next column's values (IN), else its range (not with a unique
        // key bound whole).
        if (!unique && ch.cols.size() < cols.size()) {
            const uint32_t next = uint32_t(cols[ch.cols.size()]);
            for (const auto& b: ranges) {
                if (b.col != next || b.items.empty()) continue;
                ch.in_items = b.items;
                ch.cols.push_back(next);
                bool unique_in = false;
                for (const auto& k: t.uniques) unique_in = unique_in || (k.ctr == ctr && k.cols.size() == ch.cols.size());
                const int64_t one = unique_in ? 1 : std::max<int64_t>(1, rows / int64_t(10 * ch.cols.size()));
                ch.est = std::min(rows, one * int64_t(b.items.size()));
                break;
            }
        }
        if (!unique && ch.in_items.empty() && ch.cols.size() < cols.size()) {
            const uint32_t next = uint32_t(cols[ch.cols.size()]);
            for (const auto& b: ranges) {
                if (b.col != next || !b.items.empty()) continue;
                if ((b.op == Fn::gt || b.op == Fn::ge) && !ch.lo) {
                    ch.lo = b.val;
                    ch.lo_strict = b.op == Fn::gt;
                }
                if ((b.op == Fn::lt || b.op == Fn::le) && !ch.hi) {
                    ch.hi = b.val;
                    ch.hi_strict = b.op == Fn::lt;
                }
            }
            if (ch.lo || ch.hi) {
                ch.cols.push_back(next);
                ch.est = std::max<int64_t>(1, ch.est / (ch.lo && ch.hi ? 10 : 3));
            }
        }
        if (ch.cols.empty()) continue;
        if (!best.ctr || ch.est < best.est) best = std::move(ch);
    }
    return best;
}

std::vector<ColumnBound> column_ranges(const BExprP& pred, const std::function<bool (const std::vector<int>&)>& values_ok)
{
    auto taken = [&](const std::vector<int>& vs) { return values_ok ? values_ok(vs) : vs.empty(); };
    std::vector<ColumnBound> r;
    std::vector<BExprP> cs;
    std::function<void (const BExprP&)> walk = [&](const BExprP& e) {
        if (e->kind == BK::call && e->fn == Fn::and_) {
            walk(e->args[0]);
            walk(e->args[1]);
        }
        else {
            cs.push_back(e);
        }
    };
    walk(pred);
    for (const auto& c: cs) {
        if (c->kind == BK::in_list && !c->negated && plain_column(c->args[0]) && !collate_nondeterministic(c->coll)) {
            const BExpr* const col = plain_column(c->args[0]);
            ColumnBound b{uint32_t(col->index), Fn::eq, nullptr, {}};
            bool ok = true;
            for (size_t i = 1; i < c->args.size() && ok; i++) {
                std::vector<int> vs;
                slots_of(*c->args[i], vs);
                ok = taken(vs) && key_compatible(col->type, c->args[i]->type);
                b.items.push_back(c->args[i]);
            }
            if (ok && !b.items.empty()) r.push_back(std::move(b));
            continue;
        }
        if (c->kind != BK::call || !(c->fn == Fn::lt || c->fn == Fn::le || c->fn == Fn::gt || c->fn == Fn::ge)) continue;
        // G15 (C2): a key's order is its bytes'; another collation's order is a filter's.
        if (c->coll != 0 && (c->coll == CollIndeterminate || !collation_desc(c->coll).bytes_order())) continue;
        for (int side = 0; side < 2; side++) {
            const BExpr* const col = plain_column(c->args[size_t(side)]);
            const BExprP& val = c->args[size_t(1 - side)];
            if (!col) continue;
            std::vector<int> vs;
            slots_of(*val, vs);
            if (!taken(vs) || !key_compatible(col->type, val->type)) continue;
            Fn op = c->fn;
            if (side == 1) {   // value op column: the column's op flipped
                op = op == Fn::lt ? Fn::gt : op == Fn::le ? Fn::ge : op == Fn::gt ? Fn::lt : Fn::le;
            }
            r.push_back(ColumnBound{uint32_t(col->index), op, val});
        }
    }
    return r;
}

std::vector<std::pair<uint32_t, BExprP>> column_equalities(const BExprP& pred)
{
    std::vector<std::pair<uint32_t, BExprP>> r;
    std::vector<BExprP> cs;
    std::function<void (const BExprP&)> walk = [&](const BExprP& e) {
        if (e->kind == BK::call && e->fn == Fn::and_) {
            walk(e->args[0]);
            walk(e->args[1]);
        }
        else {
            cs.push_back(e);
        }
    };
    walk(pred);
    for (const auto& c: cs) {
        // G15b: a nondeterministic collation's equality is not the keys' (bytes').
        if (!by_key(*c)) continue;
        for (int side = 0; side < 2; side++) {
            const BExpr* const col = plain_column(c->args[size_t(side)]);
            const BExprP& val = c->args[size_t(1 - side)];
            if (!col) continue;
            std::vector<int> vs;
            slots_of(*val, vs);
            if (!vs.empty() || !key_compatible(col->type, val->type)) continue;
            r.emplace_back(uint32_t(col->index), val);
        }
    }
    return r;
}

// P1e E2 (docs/sql-fts-extensions-design.md): a partitioned table's read.

int64_t table_rows(StoreAccess& st, const Table& t)
{
    if (!t.part_spec) return std::max<int64_t>(1, t.size_hint - 1);
    auto tree = partition_tree(st, t.oid);
    if (!tree || !*tree) return 1;
    auto sp = (*tree)->spans.find(t.oid);
    if (sp == (*tree)->spans.end()) return 1;
    int64_t n = 0;
    for (uint32_t i = sp->second.first; i < sp->second.second; i++) {
        auto r = (*tree)->rels.find((*tree)->leaves[i]);
        if (r != (*tree)->rels.end() && r->second.table) n += std::max<int64_t>(0, r->second.table->size_hint - 1);
    }
    return std::max<int64_t>(1, n);
}

std::shared_ptr<const PartRead> choose_part_read(StoreAccess& st, const Table& t, const std::vector<std::pair<uint32_t, BExprP>>& eqs,
                                                 size_t need_from, const std::vector<ColumnBound>& ranges)
{
    auto tree = partition_tree(st, t.oid);
    if (!tree || !*tree) return nullptr;
    auto r = std::make_shared<PartRead>();
    r->tree = *tree;
    auto nd = r->tree->nodes.find(t.oid);
    auto sp = r->tree->spans.find(t.oid);
    if (nd == r->tree->nodes.end() || sp == r->tree->spans.end() || sp->second.first >= sp->second.second) return nullptr;
    r->node = nd->second;
    r->first = sp->second.first;
    // E4: the conjuncts' columns are t's, the keys' the root's.
    const auto ord = r->tree->orders.find(t.oid);
    auto root_col = [&](uint32_t c) -> uint32_t {
        if (ord == r->tree->orders.end()) return c;
        return c < ord->second.size() && ord->second[c] >= 0 ? uint32_t(ord->second[c]) : UINT32_MAX;
    };
    // The keys' plain columns of the subtree.
    std::vector<uint8_t> key_cols(std::max(t.cols.size(), r->tree->root_cols), 0);
    std::function<void (const PartNode&)> keys_of = [&](const PartNode& n) {
        for (const auto& k: n.keys) {
            if (k.col >= 0 && size_t(k.col) < key_cols.size()) key_cols[size_t(k.col)] = 1;
        }
        for (const auto& ch: n.children) {
            if (ch.sub) keys_of(*ch.sub);
        }
    };
    keys_of(*r->node);
    bool prunes_joined = false;
    for (size_t i = 0; i < eqs.size(); i++) {
        const uint32_t c = root_col(eqs[i].first);
        if (c >= key_cols.size() || !key_cols[c]) continue;
        r->eqs.emplace_back(c, eqs[i].second);
        prunes_joined = prunes_joined || i >= need_from;
    }
    for (const auto& b: ranges) {
        const uint32_t c = root_col(uint32_t(b.col));
        if (c >= key_cols.size() || !key_cols[c]) continue;
        r->ranges.push_back(b);
        r->ranges.back().col = decltype(b.col)(c);
        prunes_joined = true;   // a nested loop's ranges are of the outer row's values
    }
    bool all_joined = true;
    int64_t est = 0;
    for (uint32_t i = sp->second.first; i < sp->second.second; i++) {
        auto rel = r->tree->rels.find(r->tree->leaves[i]);
        if (rel == r->tree->rels.end() || !rel->second.table) return nullptr;
        PartLeafRead lf;
        lf.tag = i + 1;
        lf.table = rel->second.table;
        const auto m = r->tree->orders.empty() ? ColMap{} : col_map(*r->tree, lf.table->oid, t.oid);
        if (m.same()) [[likely]] lf.ix = choose_index(st, *lf.table, eqs, need_from, ranges);
        else {
            // E4: the conjuncts' columns as the leaf's (m.at: t's column's position in the leaf).
            std::vector<std::pair<uint32_t, BExprP>> leqs;
            for (const auto& [c, e]: eqs) leqs.emplace_back(c < m.at.size() && m.at[c] >= 0 ? uint32_t(m.at[c]) : UINT32_MAX, e);
            std::vector<ColumnBound> lranges = ranges;
            for (auto& b: lranges) b.col = decltype(b.col)(size_t(b.col) < m.at.size() && m.at[size_t(b.col)] >= 0 ? m.at[size_t(b.col)] : -1);
            std::erase_if(lranges, [](const ColumnBound& b) { return int64_t(b.col) < 0 || b.col == decltype(b.col)(-1); });
            lf.ix = choose_index(st, *lf.table, leqs, need_from, lranges);
        }
        // choose_index's need_from: an equality of eqs[need_from..] among its columns.
        all_joined = all_joined && lf.ix.ctr && (eqs.size() > need_from || lf.ix.lo || lf.ix.hi || !lf.ix.in_items.empty());
        r->indexed = r->indexed || lf.ix.ctr;
        est += lf.ix.ctr ? lf.ix.est : std::max<int64_t>(1, lf.table->size_hint - 1);
        r->leaves.push_back(std::move(lf));
    }
    if (!r->indexed && r->eqs.empty() && r->ranges.empty()) return nullptr;
    // All of the root level's key columns equal to values: its children's share.
    bool exact = !r->node->keys.empty();
    for (const auto& k: r->node->keys) {
        exact = exact && k.col >= 0 && std::ranges::any_of(r->eqs, [&](const auto& e) { return e.first == uint32_t(k.col); });
    }
    if (exact) est = std::max<int64_t>(1, est / int64_t(std::max<size_t>(1, r->node->children.size())));
    else if (!r->ranges.empty()) est = std::max<int64_t>(1, est / 3);
    r->est = est;
    r->joined = all_joined || prunes_joined;
    r->ix_joined = all_joined;
    return r;
}

Expected<PlanP> plan_block(StoreAccess& st, std::vector<Unit> units, std::vector<BExprP> conjuncts, int row_width)
{
    if (units.empty()) {
        auto p = std::make_shared<Plan>();
        p->kind = PK::one;
        if (!conjuncts.empty()) {
            return filter(p, and_all(conjuncts));
        }
        return p;
    }

    // Each conjunct's units.
    struct Conj {
        BExprP e;
        UnitSet units{};
        bool used{};
    };
    std::vector<Conj> cs;
    auto unit_of = [&](int slot) {
        for (size_t u = 0; u < units.size(); u++) {
            if (slot >= units[u].lo && slot < units[u].hi) return int(u);
        }
        return 0;
    };
    std::vector<BExprP> once;       // of no unit: before them all
    for (auto& c: conjuncts) {
        std::vector<int> sl;
        slots_of(*c, sl);
        if (sl.empty() && settled(c)) {
            if (c->kind != BK::constant || c->val.null || !c->val.b) once.push_back(c);   // (TRUE says nothing)
            continue;
        }
        UnitSet m;
        for (int x: sl) m |= UnitSet::bit(size_t(unit_of(x)));
        cs.push_back(Conj{c, m});
    }

    // Greedy: the first unit, then a unit with an equality to what is joined.
    std::vector<int> map(size_t(row_width), -1);   // canonical slot -> slot of the joined row
    UnitSet joined;
    int width = 0;
    PlanP plan;
    auto place = [&](size_t u) {
        for (int i = units[u].lo; i < units[u].hi; i++) map[size_t(i)] = width + (i - units[u].lo);
        width += units[u].hi - units[u].lo;
        joined |= UnitSet::bit(u);
    };
    auto is_equi = [&](const Conj& c, size_t u) {
        if (!by_key(*c.e)) return false;
        std::vector<int> sa, sb;
        slots_of(*c.e->args[0], sa);
        slots_of(*c.e->args[1], sb);
        if (sa.empty() || sb.empty()) return false;
        UnitSet ma, mb;
        for (int x: sa) ma |= UnitSet::bit(size_t(unit_of(x)));
        for (int x: sb) mb |= UnitSet::bit(size_t(unit_of(x)));
        const UnitSet um = UnitSet::bit(u);
        if (is_lateral_unit(units[u].plan)) return false;
        return (ma == um && (mb & ~joined) == 0) || (mb == um && (ma & ~joined) == 0);
    };
    auto apply_ready = [&]() {
        std::vector<BExprP> ready;
        for (auto& c: cs) {
            if (!c.used && (c.units & ~joined) == 0) {
                c.used = true;
                ready.push_back(remap(c.e, map));
            }
        }
        if (!ready.empty()) plan = filter(plan, and_all(ready));
    };

    // External relations (R3): an equality of a column to what does not depend
    // on the FROM's row binds it; to what is joined before, a bind join may.
    auto is_ext = [&](size_t u) { return units[u].plan->kind == PK::external; };
    // The (column, value) equalities of unit u's columns, the values over no
    // slots or (`over_joined`) over the joined units' slots only.
    auto ext_eqs = [&](size_t u, bool over_joined) {
        std::vector<std::pair<uint32_t, BExprP>> r;
        for (auto& c: cs) {
            if (!by_key(*c.e)) continue;
            for (int side = 0; side < 2; side++) {
                const BExprP& col = c.e->args[size_t(side)];
                const BExprP& val = c.e->args[size_t(1 - side)];
                if (col->kind != BK::column || unit_of(col->index) != int(u)) continue;
                std::vector<int> vs;
                slots_of(*val, vs);
                bool ok = over_joined ? !vs.empty() : vs.empty();
                for (int x: vs) ok = ok && joined.test(size_t(unit_of(x)));
                if (!ok) continue;
                const uint32_t ci = uint32_t(col->index - units[u].lo);
                if (col->type.id != units[u].plan->ext->types[ci].id) continue;
                r.emplace_back(ci, over_joined ? remap(val, map) : val);
            }
        }
        return r;
    };
    // The cheapest pattern whose columns the equalities give (all of `need` used
    // when not empty); -1 when none.
    auto bestpattern = [&](size_t u, const std::vector<std::pair<uint32_t, BExprP>>& eqs, uint64_t need) {
        const auto ps = units[u].plan->ext->rel->patterns();
        uint64_t have = 0;
        for (auto& [c, e]: eqs) have |= uint64_t(1) << c;
        int32_t best = -1;
        for (size_t i = 0; i < ps.size(); i++) {
            const uint64_t eq = ps[i].eq.bits();
            if ((eq & ~have) || (need && !(eq & need))) continue;
            if (best < 0 || ps[i].cost < ps[size_t(best)].cost) best = int32_t(i);
        }
        return best;
    };
    auto bind = [&](Plan& p, int32_t pattern, const std::vector<std::pair<uint32_t, BExprP>>& eqs) {
        p.pattern = pattern;
        p.bind_cols.clear();
        p.exprs.clear();
        for (auto c: p.ext->rel->patterns()[size_t(pattern)].eq.indices()) {
            for (auto& [ec, e]: eqs) {
                if (ec == c) {
                    p.bind_cols.push_back(uint32_t(c));
                    p.exprs.push_back(e);
                    break;
                }
            }
        }
    };
    std::vector<std::vector<std::pair<uint32_t, BExprP>>> fixed(units.size());
    std::vector<double> standalone(units.size(), 0);   // its pattern's cost; -1 none
    for (size_t u = 0; u < units.size(); u++) {
        if (!is_ext(u)) continue;
        auto p = std::make_shared<Plan>(*units[u].plan);
        fixed[u] = ext_eqs(u, false);
        const int32_t pat = bestpattern(u, fixed[u], 0);
        if (pat >= 0) {
            bind(*p, pat, fixed[u]);
            standalone[u] = p->ext->rel->patterns()[size_t(pat)].cost;
        }
        else {
            p->pattern = -1;
            standalone[u] = -1;
        }
        units[u].plan = p;
    }
    // Tables (C5): an equality of an index's leading columns to what does not
    // depend on the FROM's row reads the table by the index; to what is joined
    // before, an index nested loop may read it per row. The equalities stay
    // conjuncts (checked again after the read).
    auto is_tab = [&](size_t u) { return units[u].plan->kind == PK::scan && units[u].plan->table; };
    auto tab_size = [&](size_t u) { return table_rows(st, *units[u].plan->table); };
    auto tab_eqs = [&](size_t u, bool over_joined) {
        std::vector<std::pair<uint32_t, BExprP>> r;
        for (auto& c: cs) {
            if (!by_key(*c.e)) continue;
            for (int side = 0; side < 2; side++) {
                const BExpr* const col = plain_column(c.e->args[size_t(side)]);
                const BExprP& val = c.e->args[size_t(1 - side)];
                if (!col || unit_of(col->index) != int(u)) continue;
                std::vector<int> vs;
                slots_of(*val, vs);
                bool ok = over_joined ? !vs.empty() : vs.empty();
                for (int x: vs) ok = ok && joined.test(size_t(unit_of(x)));
                if (!ok || !key_compatible(col->type, val->type)) continue;
                r.emplace_back(uint32_t(col->index - units[u].lo), over_joined ? remap(val, map) : val);
            }
        }
        return r;
    };
    using IndexChoice = IndexRead;
    auto by_index = [&](size_t u, IndexChoice ch) {
        auto p = std::make_shared<Plan>(*units[u].plan);
        p->gin = nullptr;
        p->keyed = nullptr;
        p->index = ch.ctr;
        p->bind_cols = std::move(ch.cols);
        p->exprs = std::move(ch.vals);
        p->lo = ch.lo;
        p->hi = ch.hi;
        p->lo_strict = ch.lo_strict;
        p->hi_strict = ch.hi_strict;
        p->in_items = std::move(ch.in_items);
        p->est = ch.est;
        return p;
    };
    // No index: one that the statement makes, by the equalities of the unit's columns to what its frame gives (P3).
    auto frame_keys = [&](size_t u) -> std::shared_ptr<const KeyedRead> {
        auto r = std::make_shared<KeyedRead>();
        std::vector<int> local(size_t(row_width), 0);
        for (int i = units[u].lo; i < units[u].hi; i++) local[size_t(i)] = i - units[u].lo;
        for (auto& c: cs) {
            if (c.units != UnitSet::bit(u) || !by_key(*c.e)) continue;
            for (int side = 0; side < 2; side++) {
                const BExprP& key = c.e->args[size_t(side)];
                const BExprP& val = c.e->args[size_t(1 - side)];
                std::vector<int> ks, vs;
                slots_of(*key, ks);
                slots_of(*val, vs);
                if (ks.empty() || !vs.empty() || reads_frame(key) || !reads_frame(val) || !key_compatible(key->type, val->type) || !steady_expr(key) || !steady_expr(val)) continue;
                r->keys.push_back(remap(key, local));
                r->vals.push_back(val);
                break;
            }
        }
        return r->keys.empty() ? nullptr : std::move(r);
    };
    auto by_keys = [&](size_t u) {
        auto r = frame_keys(u);
        if (!r) return;
        auto p = std::make_shared<Plan>(*units[u].plan);
        p->keyed = std::move(r);
        units[u].plan = std::move(p);
    };
    // Of an input that is no table its rows are kept, and found so.
    auto kept_by_keys = [&](size_t u) {
        const PlanP& of = units[u].plan;
        if (of->kind == PK::values || of->kind == PK::one || is_lateral_unit(of) || !same_each_run(*of)) return;
        auto r = frame_keys(u);
        if (!r) {
            // By no key, when to read them is less than to compute them.
            const Plan* rows = of.get();
            while ((rows->kind == PK::project || rows->kind == PK::filter) && rows->in) rows = rows->in.get();
            if (rows->kind == PK::scan || rows->kind == PK::range || rows->kind == PK::kept || rows->kind == PK::program || rows->kind == PK::relation) return;
            // A frame's block is one that reads it.
            if (!std::ranges::any_of(cs, [](const Conj& c) { return reads_frame(c.e); }) && !std::ranges::any_of(units, [](const Unit& x) { return reads_frame(*x.plan); })) return;
            r = std::make_shared<KeyedRead>();
        }
        auto p = std::make_shared<Plan>();
        p->kind = PK::kept;
        p->types = of->types;
        p->names = of->names;
        p->reads = plan_rows(st, *of);
        p->keyed = std::move(r);
        p->inputs = {of};
        units[u].plan = std::move(p);
    };
    // The ranges `column op value` of unit u's columns, the values over no slots.
    auto tab_ranges = [&](size_t u) {
        std::vector<ColumnBound> r;
        for (auto& c: cs) {
            if (c.units != UnitSet::bit(u)) continue;
            for (auto& b: column_ranges(c.e)) {
                if (unit_of(int(b.col)) != int(u)) continue;
                b.col -= uint32_t(units[u].lo);
                r.push_back(std::move(b));
            }
        }
        return r;
    };
    // A relation of a recursion, its rows by the values that are known before the block's: it has an index by any columns.
    // (Of the new rows all are read: they are few, and those of a value are met among the old ones.)
    const auto of_recursion = [&](size_t u) { return units[u].plan->kind == PK::relation; };
    const auto relation_by_keys = [&](size_t u) {
        if (units[u].plan->round == Round::fresh || !units[u].plan->exprs.empty()) return;
        std::shared_ptr<Plan> p;
        for (auto& [col, val]: tab_eqs(u, false)) {
            if (!steady_expr(val) || (p && std::ranges::contains(p->bind_cols, col))) continue;
            if (!p) p = std::make_shared<Plan>(*units[u].plan);
            p->bind_cols.push_back(col);
            p->exprs.push_back(val);
        }
        if (p) units[u].plan = std::move(p);
    };
    std::vector<int64_t> est(units.size(), 1000);   // a unit's rows, estimated
    for (size_t u = 0; u < units.size(); u++) {
        const Plan* rows = units[u].plan.get();
        while (rows->kind == PK::project && rows->in) rows = rows->in.get();
        if ((rows->kind == PK::relation || rows->kind == PK::worktable) && rows->est >= 0) est[u] = rows->est;
        if (rows->kind == PK::values) est[u] = std::max<int64_t>(1, int64_t(rows->rows.size()));
        if (!is_tab(u)) {
            if (of_recursion(u)) relation_by_keys(u);
            else kept_by_keys(u);
            continue;
        }
        est[u] = tab_size(u);
        auto eqs = tab_eqs(u, false);
        if (units[u].plan->table->part_spec) {
            // E2: a partitioned table's leaves pruned, each by its index.
            if (auto pr = choose_part_read(st, *units[u].plan->table, eqs, eqs.size(), tab_ranges(u))) {
                auto p = std::make_shared<Plan>(*units[u].plan);
                p->part = pr;
                est[u] = std::min(est[u], pr->est);
                p->est = est[u];
                units[u].plan = p;
            }
            else by_keys(u);
            continue;
        }
        auto ch = choose_index(st, *units[u].plan->table, eqs, eqs.size(), tab_ranges(u));
        // A range alone, its bounds the frame's: nobody knows how much of the table that is.
        const auto framed = [](const BExprP& e) { return e && reads_frame(e); };
        if (ch.ctr && ch.vals.empty() && ch.in_items.empty() && (framed(ch.lo) || framed(ch.hi)) && frame_keys(u)) {
            by_keys(u);
            continue;
        }
        if (ch.ctr) {
            est[u] = ch.est;
            units[u].plan = by_index(u, std::move(ch));
            continue;
        }
        // Else a GIN index's conjunct (G3).
        const auto gins = st.gin_indexes_of(*units[u].plan->table);
        if (gins.empty()) {
            by_keys(u);
            continue;
        }
        for (auto& c: cs) {
            if (c.units != UnitSet::bit(u)) continue;
            auto g = gin_read(*c.e, gins, [&](int slot) { return unit_of(slot) == int(u); }, units[u].lo);
            if (!g) continue;
            auto p = std::make_shared<Plan>(*units[u].plan);
            p->index = g->ctr;
            p->gin = std::move(g);
            est[u] = std::max<int64_t>(1, tab_size(u) / 10);
            p->est = est[u];
            units[u].plan = p;
            break;
        }
        if (!units[u].plan->gin) by_keys(u);
    }

    // LATERAL units: placed after the units they refer to, never by a hash join.
    std::vector<UnitSet> deps(units.size());
    for (size_t u = 0; u < units.size(); u++) {
        if (!is_lateral_unit(units[u].plan)) continue;
        for (const auto& e: units[u].plan->exprs) {
            std::vector<int> sl;
            slots_of(*e, sl);
            for (int x: sl) deps[u] |= UnitSet::bit(size_t(unit_of(x)));
        }
    }
    auto placeable = [&](size_t u) {
        return (!is_ext(u) || standalone[u] >= 0) && (deps[u] & ~joined) == 0;
    };

    // First a unit of ours (an external one may then be bound by it), else the
    // cheapest external one that reads alone.
    size_t first = units.size();
    for (size_t u = 0; u < units.size() && first == units.size(); u++) {
        if (!is_ext(u) && placeable(u)) first = u;
    }
    for (size_t u = 0; u < units.size() && first == units.size(); u++) {
        if (placeable(u)) first = u;
    }
    for (size_t u = 0; u < units.size(); u++) {
        if (first < units.size() && is_ext(first) && placeable(u) && standalone[u] < standalone[first]) first = u;
    }
    // A step's rows before a table scanned: the others' hash tables are kept from step to step.
    if (first < units.size() && is_tab(first) && !units[first].plan->index) {
        for (size_t u = 0; u < units.size(); u++) {
            if (!placeable(u) || is_lateral_unit(units[u].plan) || !reads_recursion(*units[u].plan)) continue;
            first = u;
            break;
        }
    }
    // A table read by an index before a table scanned.
    if (first < units.size() && is_tab(first)) {
        for (size_t u = 0; u < units.size(); u++) {
            if (is_tab(u) && placeable(u) && (units[u].plan->index || units[u].plan->part) && est[u] < est[first]) first = u;
        }
    }
    // Few rows before a large table that is read by their values: a table scanned that is written first was read whole.
    // A subquery's rows are taken for 1000, as elsewhere.
    if (first < units.size() && is_tab(first) && !units[first].plan->index && !units[first].plan->part) {
        const auto rows_at_most = [&](size_t u) {
            const Plan* p = units[u].plan.get();
            while (p->kind == PK::project && p->in) p = p->in.get();
            return is_tab(u) || p->kind == PK::values ? est[u] : p->kind == PK::one ? 1 : int64_t(1000);
        };
        const size_t table = first;
        for (size_t u = 0; u < units.size() && first == table; u++) {
            if (u == table || is_ext(u) || !placeable(u) || is_lateral_unit(units[u].plan) || rows_at_most(u) * 8 > tab_size(table)) continue;
            const auto before = map;
            place(u);
            const auto eqs = tab_eqs(table, true);
            map = before;
            width = 0;
            joined = {};
            if (eqs.empty()) continue;
            if (units[table].plan->table->part_spec) {
                const auto pr = choose_part_read(st, *units[table].plan->table, eqs, 0, {});
                if (pr && pr->joined && pr->ix_joined) first = u;
            }
            else if (choose_index(st, *units[table].plan->table, eqs, 0, {}).ctr) first = u;
        }
    }
    // A rule of a recursion begins with what is new.
    for (size_t u = 0; u < units.size(); u++) {
        if (of_recursion(u) && units[u].plan->round == Round::fresh) first = u;
    }
    if (first == units.size()) first = 0;
    int64_t left_est = est[first];
    place(first);
    plan = is_lateral_unit(units[first].plan) ? lateral_join(units[first].plan, nullptr, map, JoinKind::inner)
                                              : units[first].plan;
    apply_ready();
    for (size_t step = 1; step < units.size(); step++) {
        // A bind join, when it reads an external relation cheaper.
        bool bound = false;
        for (size_t u = 0; u < units.size() && !bound; u++) {
            if (joined.test(u) || !is_ext(u)) continue;
            auto eqs = fixed[u];
            uint64_t need = 0;
            for (auto& [c, e]: ext_eqs(u, true)) {
                eqs.emplace_back(c, e);
                need |= uint64_t(1) << c;
            }
            if (!need) continue;
            const int32_t pat = bestpattern(u, eqs, need);
            if (pat < 0) continue;
            const double cost = units[u].plan->ext->rel->patterns()[size_t(pat)].cost;
            if (standalone[u] >= 0 && cost >= standalone[u]) continue;
            auto ep = std::make_shared<Plan>(*units[u].plan);
            bind(*ep, pat, eqs);
            auto j = std::make_shared<Plan>();
            j->kind = PK::bind_join;
            j->in = plan;
            j->in2 = ep;
            j->types = plan->types;
            j->types.insert(j->types.end(), ep->types.begin(), ep->types.end());
            j->names = plan->names;
            j->names.insert(j->names.end(), ep->names.begin(), ep->names.end());
            place(u);
            std::vector<BExprP> ready;
            for (auto& c: cs) {
                if (!c.used && (c.units & ~joined) == 0) {
                    c.used = true;
                    ready.push_back(remap(c.e, map));
                }
            }
            if (!ready.empty()) j->pred = and_all(ready);
            plan = j;
            bound = true;
        }
        if (bound) continue;

        // An index nested loop (C5): the left side few beside the table. Its
        // key: equalities, then the next column's IN list or range, to values
        // of the rows joined before (and constants).
        for (size_t u = 0; u < units.size() && !bound; u++) {
            if (joined.test(u) || !is_tab(u)) continue;
            auto eqs = tab_eqs(u, false);
            const size_t from = eqs.size();
            for (auto& e: tab_eqs(u, true)) eqs.push_back(std::move(e));
            const UnitSet self = UnitSet::bit(u);
            std::vector<ColumnBound> ranges;
            for (auto& c: cs) {
                if (c.used || !(c.units & self) || (c.units & ~(joined | self)) != 0 || c.units == self) continue;
                auto over_joined = [&](const std::vector<int>& vs) {
                    bool ok = !vs.empty();
                    for (int x: vs) ok = ok && joined.test(size_t(unit_of(x)));
                    return ok;
                };
                for (auto& b: column_ranges(c.e, over_joined)) {
                    if (unit_of(int(b.col)) != int(u)) continue;
                    b.col -= uint32_t(units[u].lo);
                    if (b.val) b.val = remap(b.val, map);
                    for (auto& it: b.items) it = remap(it, map);
                    ranges.push_back(std::move(b));
                }
            }
            if (eqs.size() == from && ranges.empty()) continue;
            if (units[u].plan->table->part_spec) {
                // E2: a partitioned table's leaves by the joined row's values:
                // each leaf's index, or the pruning, reads by them.
                auto pr = choose_part_read(st, *units[u].plan->table, eqs, from, ranges);
                // Every leaf by its index: as a table's index (its rows few beside
                // the table's); by the pruning alone, a leaf's scan a row: the
                // rows so read few.
                if (!pr || !pr->joined || left_est * 8 > tab_size(u) || (!pr->ix_joined && left_est * pr->est > tab_size(u) * 4)) continue;
                left_est = std::max<int64_t>(1, left_est * pr->est);
                auto sp = std::make_shared<Plan>(*units[u].plan);
                sp->keyed = nullptr;
                sp->part = std::move(pr);
                auto j = std::make_shared<Plan>();
                j->kind = PK::bind_join;
                j->in = plan;
                j->in2 = sp;
                j->types = plan->types;
                j->types.insert(j->types.end(), sp->types.begin(), sp->types.end());
                j->names = plan->names;
                j->names.insert(j->names.end(), sp->names.begin(), sp->names.end());
                place(u);
                std::vector<BExprP> ready;
                for (auto& c: cs) {
                    if (!c.used && (c.units & ~joined) == 0) {
                        c.used = true;
                        ready.push_back(remap(c.e, map));
                    }
                }
                if (!ready.empty()) j->pred = and_all(ready);
                plan = j;
                bound = true;
                continue;
            }
            auto ch = choose_index(st, *units[u].plan->table, eqs, from, ranges);
            // Of the joined values: an equality (choose_index's need_from), or the range or IN list.
            const bool joined_key = eqs.size() > from || ch.lo || ch.hi || !ch.in_items.empty();
            if (!ch.ctr || !joined_key || left_est * 8 > tab_size(u)) continue;
            left_est = std::max<int64_t>(1, left_est * ch.est);
            auto sp = std::make_shared<Plan>(*units[u].plan);
            sp->gin = nullptr;
            sp->keyed = nullptr;
            sp->index = ch.ctr;
            sp->bind_cols = std::move(ch.cols);
            sp->exprs = std::move(ch.vals);
            sp->lo = ch.lo;   // a standalone choice's range is of another index
            sp->hi = ch.hi;
            sp->lo_strict = ch.lo_strict;
            sp->hi_strict = ch.hi_strict;
            sp->in_items = std::move(ch.in_items);
            auto j = std::make_shared<Plan>();
            j->kind = PK::bind_join;
            j->in = plan;
            j->in2 = sp;
            j->types = plan->types;
            j->types.insert(j->types.end(), sp->types.begin(), sp->types.end());
            j->names = plan->names;
            j->names.insert(j->names.end(), sp->names.begin(), sp->names.end());
            place(u);
            std::vector<BExprP> ready;
            for (auto& c: cs) {
                if (!c.used && (c.units & ~joined) == 0) {
                    c.used = true;
                    ready.push_back(remap(c.e, map));
                }
            }
            if (!ready.empty()) j->pred = and_all(ready);
            plan = j;
            bound = true;
        }
        if (bound) continue;

        // A relation of a recursion, by its index: one that is computed for others here, another one when it is not asked.
        const auto by_its_index = [&](size_t u) {
            if (joined.test(u) || !of_recursion(u) || units[u].plan->round == Round::fresh || units[u].plan->asked >= 0) return false;
            const Plan& rel = *units[u].plan;
            auto j = std::make_shared<Plan>();
            j->key_cols = rel.bind_cols;
            j->exprs = rel.exprs;
            std::vector<Conj*> by;
            for (auto& c: cs) {
                if (c.used || !is_equi(c, u)) continue;
                for (int side = 0; side < 2; side++) {
                    const BExpr* const col = plain_column(c.e->args[size_t(side)]);
                    const BExprP& val = c.e->args[size_t(1 - side)];
                    if (!col || unit_of(col->index) != int(u) || !key_compatible(col->type, val->type) || !steady_expr(val)) continue;
                    const uint32_t at = uint32_t(col->index - units[u].lo);
                    if (std::ranges::contains(j->key_cols, at)) continue;
                    j->key_cols.push_back(at);
                    j->exprs.push_back(remap(val, map));
                    by.push_back(&c);
                    break;
                }
            }
            if (by.empty()) return false;
            for (Conj* const c: by) c->used = true;
            j->kind = PK::lookup;
            j->in = plan;
            j->inputs = rel.inputs;
            j->recursion = rel.recursion;
            j->cte = rel.cte;
            j->round = rel.round;
            for (size_t i = 0; i < rel.types.size(); i++) j->take.push_back(uint32_t(i));
            j->types = plan->types;
            j->types.append_range(rel.types);
            j->names = plan->names;
            j->names.append_range(rel.names);
            place(u);
            std::vector<BExprP> ready;
            for (auto& c: cs) {
                if (!c.used && (c.units & ~joined) == 0) {
                    c.used = true;
                    ready.push_back(remap(c.e, map));
                }
            }
            if (!ready.empty()) j->pred = and_all(ready);
            plan = std::move(j);
            return true;
        };
        // (All rows of a recursion are there already when another input reads them.)
        const auto all_there = [&](size_t u) {
            return std::ranges::any_of(units, [&](const Unit& x) { return &x != &units[u] && x.plan->kind == PK::relation && x.plan->asked < 0 && x.plan->recursion == units[u].plan->recursion; });
        };
        for (size_t u = 0; u < units.size() && !bound; u++) bound = of_recursion(u) && (units[u].plan->inputs.empty() || all_there(u)) && by_its_index(u);
        if (bound) continue;

        // V-f: a view or a subquery by the values of the rows joined before, these few beside its tables'.
        for (size_t u = 0; u < units.size() && !bound; u++) {
            if (joined.test(u) || !units[u].by_values || left_est * 8 > plan_rows(st, *units[u].plan)) continue;
            std::vector<std::pair<uint32_t, SqlType>> cols;
            std::vector<BExprP> vals;
            for (auto& [col, val]: tab_eqs(u, true)) {
                if (!steady_expr(val) || std::ranges::contains(cols, col, &std::pair<uint32_t, SqlType>::first)) continue;
                cols.emplace_back(col, val->type);
                vals.push_back(std::move(val));
            }
            if (cols.empty()) continue;
            LOGOS_TRY(auto by, units[u].by_values(cols));
            if (!by) continue;
            auto j = std::make_shared<Plan>();
            j->kind = PK::lateral;
            j->join = JoinKind::inner;
            j->in = plan;
            j->in2 = std::move(by);
            j->exprs = std::move(vals);
            j->types = plan->types;
            j->types.insert(j->types.end(), units[u].plan->types.begin(), units[u].plan->types.end());
            j->names = plan->names;
            j->names.insert(j->names.end(), units[u].plan->names.begin(), units[u].plan->names.end());
            place(u);
            std::vector<BExprP> ready;
            for (auto& c: cs) {
                if (!c.used && (c.units & ~joined) == 0) {
                    c.used = true;
                    ready.push_back(remap(c.e, map));
                }
            }
            if (!ready.empty()) j->pred = and_all(ready);
            plan = j;
            bound = true;
        }
        if (bound) continue;

        for (size_t u = 0; u < units.size() && !bound; u++) bound = by_its_index(u);
        if (bound) continue;

        size_t next = 0;
        bool found = false;
        for (size_t u = 0; u < units.size() && !found; u++) {
            if ((joined & UnitSet::bit(u)) || !placeable(u)) continue;
            for (auto& c: cs) {
                if (!c.used && is_equi(c, u)) {
                    next = u;
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            for (size_t u = 0; u < units.size() && !found; u++) {
                if (!(joined & UnitSet::bit(u)) && placeable(u)) {
                    next = u;
                    found = true;
                }
            }
        }
        if (!found) {
            for (size_t u = 0; u < units.size(); u++) {
                if (!(joined & UnitSet::bit(u))) {
                    next = u;   // an external relation its run refuses: the message there
                    break;
                }
            }
        }
        const Unit& un = units[next];
        if (!un.groups) left_est = std::max(left_est, est[next]);      // (an aggregate is one row for each of those before it)
        if (is_lateral_unit(un.plan)) {
            // Many rows before it: one read of its tables for all of them.
            PlanP grouped;
            if (un.groups && left_est * 8 > plan_rows(st, *un.plan->in2)) {
                LOGOS_TRY(const auto g, un.groups());
                grouped = grouped_join(g, *un.plan, plan, map);
            }
            auto j = grouped ? grouped : lateral_join(un.plan, plan, map, JoinKind::inner);
            place(next);
            std::vector<BExprP> ready;
            for (auto& c: cs) {
                if (!c.used && (c.units & ~joined) == 0) {
                    c.used = true;
                    ready.push_back(remap(c.e, map));
                }
            }
            if (grouped) {
                plan = filtered(std::move(grouped), ready);
                continue;
            }
            if (!ready.empty()) j->pred = and_all(ready);
            plan = j;
            continue;
        }
        auto j = std::make_shared<Plan>();
        j->kind = PK::join;
        j->join = JoinKind::inner;
        j->in = plan;
        j->in2 = un.plan;
        j->types = plan->types;
        j->types.insert(j->types.end(), un.plan->types.begin(), un.plan->types.end());
        j->names = plan->names;
        j->names.insert(j->names.end(), un.plan->names.begin(), un.plan->names.end());
        std::vector<int> local(size_t(row_width), 0);
        for (int i = un.lo; i < un.hi; i++) local[size_t(i)] = i - un.lo;
        for (auto& c: cs) {
            if (c.used || !is_equi(c, next)) continue;
            std::vector<int> sa;
            slots_of(*c.e->args[0], sa);
            const bool a_is_new = unit_of(sa[0]) == int(next);
            auto le = a_is_new ? c.e->args[1] : c.e->args[0];
            auto re = a_is_new ? c.e->args[0] : c.e->args[1];
            j->exprs.push_back(remap(le, map));
            j->exprs2.push_back(remap(re, local));
            c.used = true;
        }
        j->keep_build = same_build(*j);
        place(next);
        // The rest that the join makes ready: its residual.
        std::vector<BExprP> ready;
        for (auto& c: cs) {
            if (!c.used && (c.units & ~joined) == 0) {
                c.used = true;
                ready.push_back(remap(c.e, map));
            }
        }
        if (!ready.empty()) j->pred = and_all(ready);
        plan = j;
    }

    // Back to the canonical order of slots.
    bool identity = true;
    for (int i = 0; i < row_width; i++) {
        if (map[size_t(i)] != i) identity = false;
    }
    if (!identity) {
        auto p = std::make_shared<Plan>();
        p->kind = PK::project;
        p->in = plan;
        p->types.resize(size_t(row_width));
        p->names.resize(size_t(row_width));
        for (int i = 0; i < row_width; i++) {
            p->types[size_t(i)] = plan->types[size_t(map[size_t(i)])];
            p->names[size_t(i)] = plan->names[size_t(map[size_t(i)])];
            p->exprs.push_back(column_at(map[size_t(i)], p->types[size_t(i)]));
        }
        plan = p;
    }
    return filtered_once(std::move(plan), once);
}

namespace {

// Of rows that differ in nothing that is read the first one is enough.
PlanP first_row(PlanP p)
{
    const PK k = p->kind;
    if (k == PK::one || k == PK::limit || (k == PK::aggregate && p->exprs.empty())) return p;
    auto one = std::make_shared<BExpr>();
    one->kind = BK::constant;
    one->type = SqlType{TypeId::int8};
    one->val = Value::of_int(TypeId::int8, 1);
    set_key(*one);
    auto r = std::make_shared<Plan>();
    r->kind = PK::limit;
    r->types = p->types;
    r->names = p->names;
    r->limit = std::move(one);
    r->in = std::move(p);
    return r;
}

// Whether an entry of the index that the join reads says that the row is there and that it meets the join's conditions: they are
// equalities that it is found by, of types whose equal values are one key. (All that a scan is bound by stays in the join's conditions.)
bool found_by_index(const Plan& j)
{
    const Plan& s = *j.in2;
    if (s.kind != PK::scan || !s.index) return false;
    const auto one_key = [](TypeId t) {
        return is_integer(t) || t == TypeId::text || t == TypeId::varchar || t == TypeId::date || t == TypeId::uuid || t == TypeId::timestamp || t == TypeId::timestamptz;
    };
    std::vector<BExprP> cs;
    if (j.pred) conjuncts_of(j.pred, cs);
    return std::ranges::all_of(cs, [&](const BExprP& c) {
        if (!by_key(*c)) return false;
        for (const size_t side: {0u, 1u}) {
            const BExpr* const col = plain_column(c->args[side]);
            for (size_t i = 0; col && i < s.exprs.size(); i++) {
                if (size_t(col->index) == j.in->types.size() + s.bind_cols[i] && one_key(col->type.id) && s.exprs[i]->key == c->args[1 - side]->key) return true;
            }
        }
        return false;
    });
}

// Whether a plan has an expression in it that may do more than give a value: a function that writes is called for each row, whoever
// reads what it gives. (Plans share their inputs.)
struct Volatile {
    std::unordered_map<const Plan*, bool> known;

    bool operator()(const Plan& p)
    {
        if (const auto at = known.find(&p); at != known.end()) return at->second;
        bool r = any_own(p, [](const BExprP& e) { return !steady_expr(e); }) || (p.in && (*this)(*p.in)) || (p.in2 && (*this)(*p.in2));
        for (const auto& x: p.inputs) r = r || (x && (*this)(*x));
        return known[&p] = r;
    }
};

// `need`: the columns that are read.
PlanP as_a_set(const PlanP& p, std::vector<bool> need, Volatile& is_volatile)
{
    const auto reads = [](const BExprP& e, std::vector<bool>& to) {
        if (!e) return;
        std::vector<int> slots;
        slots_of(*e, slots);
        for (const int s: slots) to[size_t(s)] = true;
    };
    const auto steady = [](const std::vector<BExprP>& es) { return std::ranges::all_of(es, steady_expr); };
    const auto input = [&](const PlanP& in, std::vector<bool> read) {
        const bool none = std::ranges::find(read, true) == read.end() && !is_volatile(*in);
        auto r = as_a_set(in, std::move(read), is_volatile);
        return none ? first_row(std::move(r)) : r;
    };
    switch (p->kind) {
        case PK::project: {
            if (!steady(p->exprs)) return p;
            std::vector<bool> read(p->in->types.size());
            for (size_t i = 0; i < p->exprs.size(); i++) {
                if (need[i]) reads(p->exprs[i], read);
            }
            auto r = std::make_shared<Plan>(*p);
            r->in = input(p->in, std::move(read));
            return r;
        }
        case PK::filter: {
            // (One that is computed once reads no row, and is the same for any number of them.)
            if (!p->once && !steady_expr(p->pred)) return p;
            if (!p->once) reads(p->pred, need);
            auto r = std::make_shared<Plan>(*p);
            r->in = input(p->in, std::move(need));
            return r;
        }
        case PK::setop: {
            if (p->setop != SetOp::union_) return p;
            auto r = std::make_shared<Plan>(*p);
            r->in = input(p->in, need);
            r->in2 = input(p->in2, std::move(need));
            return r;
        }
        case PK::join: case PK::bind_join: case PK::lateral: case PK::lookup: {
            if (p->join == JoinKind::right || p->join == JoinKind::full || p->mode != LookupMode::join) return p;
            if (!steady(p->exprs) || !steady(p->exprs2) || (p->pred && !steady_expr(p->pred))) return p;
            const size_t w = p->in->types.size();
            auto r = std::make_shared<Plan>(*p);
            r->first = std::find(need.begin() + ptrdiff_t(w), need.end(), true) == need.end() && !(p->in2 && is_volatile(*p->in2));
            reads(p->pred, need);
            need.resize(w);
            for (const auto& e: p->exprs) reads(e, need);
            // (What a bind join's right side reads of the left row its conditions read too.)
            if (p->kind == PK::bind_join && r->first && found_by_index(*p)) {
                auto only = std::make_shared<Plan>(*p->in2);
                only->found = true;
                r->in2 = std::move(only);
                r->pred = nullptr;
            }
            r->in = input(p->in, std::move(need));
            return r;
        }
        default: return p;
    }
}

}   // namespace

PlanP as_a_set(const PlanP& p)
{
    Volatile is_volatile;
    return as_a_set(p, std::vector<bool>(p->types.size(), true), is_volatile);
}

Expected<PlanP> plan_outer_join(StoreAccess& st, JoinKind kind, PlanP lp, PlanP rp, BExprP cond, int lo, int mid, int width)
{
    auto p = std::make_shared<Plan>();
    p->kind = PK::join;
    p->join = kind;
    p->in = lp;
    p->in2 = rp;
    p->types = lp->types;
    p->types.insert(p->types.end(), rp->types.begin(), rp->types.end());
    p->names = lp->names;
    p->names.insert(p->names.end(), rp->names.begin(), rp->names.end());
    // Hash keys: the equalities between the sides.
    std::vector<BExprP> cs, rest;
    if (cond) conjuncts_of(cond, cs);
    const int lw = int(lp->types.size());
    for (auto& c: cs) {
        bool key = false;
        if (by_key(*c)) {
            std::vector<int> sa, sb;
            slots_of(*c->args[0], sa);
            slots_of(*c->args[1], sb);
            auto side = [&](const std::vector<int>& v) {
                int r = 0;
                for (int x: v) r |= (x - lo) < lw ? 1 : 2;
                return r;
            };
            const int a = side(sa), b = side(sb);
            if ((a == 1 && b == 2) || (a == 2 && b == 1)) {
                std::vector<int> lmap(size_t(width), 0), rmap(size_t(width), 0);
                for (int i = 0; i < width; i++) {
                    lmap[size_t(i)] = i - lo;
                    rmap[size_t(i)] = i - lo - lw;
                }
                auto le = a == 1 ? c->args[0] : c->args[1];
                auto re = a == 1 ? c->args[1] : c->args[0];
                p->exprs.push_back(remap(le, lmap));
                p->exprs2.push_back(remap(re, rmap));
                key = true;
            }
        }
        if (!key) rest.push_back(c);
    }
    p->keep_build = same_build(*p);
    if (!rest.empty()) {
        std::vector<int> map(size_t(width), 0);
        for (int i = 0; i < width; i++) map[size_t(i)] = i - lo;
        p->pred = remap(and_all(rest), map);
    }
    if (p->join == JoinKind::cross) p->join = JoinKind::inner;
    // A LEFT join of a table by an index (C5): per left row, its key's
    // equalities, IN list or range to values of the left row. When there is no
    // hash key (a nested loop otherwise), or the left side is a table few
    // beside the right.
    if (p->join == JoinKind::left && rp->kind == PK::scan && rp->table && !rp->index && !rp->part) {
        auto of_left = [&](const std::vector<int>& vs) {
            bool ok = !vs.empty();
            for (int x: vs) ok = ok && x >= lo && x < mid;
            return ok;
        };
        std::vector<int> lmap(size_t(width), 0);
        for (int i = 0; i < width; i++) lmap[size_t(i)] = i - lo;
        std::vector<std::pair<uint32_t, BExprP>> eqs;
        std::vector<ColumnBound> ranges;
        for (auto& c: cs) {
            if (by_key(*c)) {
                for (int side = 0; side < 2; side++) {
                    const BExpr* const col = plain_column(c->args[size_t(side)]);
                    const BExprP& val = c->args[size_t(1 - side)];
                    if (!col || col->index < mid || col->index >= width) continue;
                    std::vector<int> vs;
                    slots_of(*val, vs);
                    if (!of_left(vs) || !key_compatible(col->type, val->type)) continue;
                    eqs.emplace_back(uint32_t(col->index - mid), remap(val, lmap));
                }
            }
            for (auto& b: column_ranges(c, of_left)) {
                if (int(b.col) < mid || int(b.col) >= width) continue;
                b.col -= uint32_t(mid);
                if (b.val) b.val = remap(b.val, lmap);
                for (auto& it: b.items) it = remap(it, lmap);
                ranges.push_back(std::move(b));
            }
        }
        const int64_t right_rows = table_rows(st, *rp->table);
        const int64_t left_rows = rows_of(st, *lp);
        // E2: a partitioned table's leaves by the left row's values.
        std::shared_ptr<const PartRead> pr;
        if (rp->table->part_spec && !(eqs.empty() && ranges.empty())) {
            pr = choose_part_read(st, *rp->table, eqs, 0, ranges);
            if (pr && (!pr->joined || (!p->exprs.empty() && left_rows * 8 > right_rows))) pr = nullptr;
        }
        auto ch = rp->table->part_spec ? IndexRead{} : choose_index(st, *rp->table, eqs, 0, ranges);
        if (pr) {
            auto sp = std::make_shared<Plan>(*rp);
            sp->part = std::move(pr);
            auto j = std::make_shared<Plan>();
            j->kind = PK::bind_join;
            j->join = JoinKind::left;
            j->in = lp;
            j->in2 = sp;
            j->types = p->types;
            j->names = p->names;
            if (cond) j->pred = remap(cond, lmap);
            p = j;
        }
        else if (ch.ctr && (p->exprs.empty() || left_rows * 8 <= right_rows)) {
            auto sp = std::make_shared<Plan>(*rp);
            sp->index = ch.ctr;
            sp->bind_cols = std::move(ch.cols);
            sp->exprs = std::move(ch.vals);
            sp->lo = ch.lo;
            sp->hi = ch.hi;
            sp->lo_strict = ch.lo_strict;
            sp->hi_strict = ch.hi_strict;
            sp->in_items = std::move(ch.in_items);
            auto j = std::make_shared<Plan>();
            j->kind = PK::bind_join;
            j->join = JoinKind::left;
            j->in = lp;
            j->in2 = sp;
            j->types = p->types;
            j->names = p->names;
            if (cond) j->pred = remap(cond, lmap);   // the whole ON, checked again after the read
            p = j;
        }
    }
    // The conditions of ON that read the padded table alone: on its rows, before the join (P1).
    if (p->kind == PK::join && p->join == JoinKind::left && rp->kind == PK::scan && rp->table && !rest.empty()) {
        std::vector<int> all(size_t(width), 0), right(size_t(width), 0);
        for (int i = 0; i < width; i++) {
            all[size_t(i)] = i - lo;
            right[size_t(i)] = i - mid;
        }
        std::vector<BExprP> own, joined;
        for (auto& c: rest) {
            std::vector<int> slots;
            slots_of(*c, slots);
            if (slots.empty() ? settled(c) : moves_to(c, mid, width)) own.push_back(remap(c, right));
            else joined.push_back(remap(c, all));
        }
        if (!own.empty()) {
            const int w = width - mid;
            LOGOS_TRY(p->in2, plan_block(st, {Unit{{rp, 0, w}, {}}}, std::move(own), w));
            p->keep_build = same_build(*p);
            p->pred = joined.empty() ? BExprP{} : and_all(joined);
        }
    }
    return p;
}

TargetRead plan_target_read(StoreAccess& st, const Table& t, const BExprP& where)
{
    TargetRead r;
    if (t.part_spec) r.by_part = choose_part_read(st, t, column_equalities(where), SIZE_MAX, column_ranges(where));
    else r.by_index = choose_index(st, t, column_equalities(where), SIZE_MAX, column_ranges(where));
    return r;
}

TargetRead plan_key_read(StoreAccess& st, const Table& t, const std::vector<int>& key)
{
    std::vector<std::pair<uint32_t, BExprP>> eqs;
    for (size_t i = 0; i < key.size(); i++) eqs.emplace_back(uint32_t(key[i]), column_at(int(i), t.cols[size_t(key[i])].type));
    TargetRead r;
    if (t.part_spec) {
        r.by_part = choose_part_read(st, t, eqs, SIZE_MAX, {});
        if (r.by_part && !std::ranges::all_of(r.by_part->leaves, [&](const PartLeafRead& l) { return l.ix.ctr && l.ix.vals.size() == key.size(); })) r.by_part = nullptr;
        return r;
    }
    r.by_index = choose_index(st, t, eqs, SIZE_MAX, {});
    if (r.by_index.vals.size() != key.size()) r.by_index = {};
    return r;
}

std::shared_ptr<const OrderRead> order_read(StoreAccess& st, const Plan& sort)
{
    // The keys as columns of the table: down through what gives each row as it comes.
    struct Key {
        int col;
        bool desc, nulls_first;
    };
    std::vector<Key> keys;
    auto column = [](const BExprP& e) {
        // G15 (C2): an index's order is the bytes'; another collation's is not.
        return e->kind == BK::column && (e->type.coll == 0 || (e->type.coll != CollIndeterminate && collation_desc(e->type.coll).bytes_order()))
            ? e->index : -1;
    };
    for (size_t i = 0; i < sort.exprs.size(); i++) {
        keys.push_back({column(sort.exprs[i]), bool(sort.desc[i]), bool(sort.nulls_first[i])});
        if (keys.back().col < 0) return nullptr;
    }
    const Plan* p = sort.in.get();
    for (; p->kind == PK::project || p->kind == PK::filter; p = p->in.get()) {
        if (p->jit) return nullptr;
        if (p->kind == PK::filter) continue;
        for (auto& k: keys) {
            k.col = column(p->exprs[size_t(k.col)]);
            if (k.col < 0) return nullptr;
        }
    }
    if (p->kind != PK::scan || p->jit || !p->table || p->table->part_spec || p->part || p->gin || p->keyed || !p->in_items.empty()) return nullptr;
    const Table& t = *p->table;
    const size_t neq = p->exprs.size();
    const bool ranged = p->lo || p->hi;
    auto bound = [&](int c) { return std::find(p->bind_cols.begin(), p->bind_cols.begin() + ptrdiff_t(neq), uint32_t(c)) - p->bind_cols.begin(); };

    std::shared_ptr<OrderRead> best;
    for (const auto& [ctr, cols]: st.catalog().indexes_of(t)) {
        auto r = std::make_shared<OrderRead>();
        r->ctr = ctr;
        // The columns that have one value each lead it.
        if (cols.size() < neq) continue;
        for (size_t i = 0; i < neq; i++) {
            if (const auto at = size_t(bound(cols[i])); at < neq) r->eq.push_back(uint32_t(at));
        }
        if (r->eq.size() != neq) continue;
        const auto unique = std::ranges::any_of(t.uniques, [&, c = ctr](const UniqueKey& u) { return u.ctr == c; });
        size_t at = neq;
        bool one = unique, ok = true, first = true;   // one: a row at most for the columns so far, once all of them are there
        for (const auto& k: keys) {
            if (size_t(bound(k.col)) < neq) continue;
            if (at == cols.size() && one) break;      // nothing is left to order
            const auto& c = t.cols[size_t(k.col)];
            ok = at < cols.size() && cols[at] == k.col && (first || k.desc == r->backward) && (c.not_null || k.nulls_first == k.desc);
            if (!ok) break;
            if (first) r->backward = k.desc;
            first = false;
            one = one && c.not_null;
            r->cols += (r->cols.empty() ? "" : ", ") + c.name;
            at++;
        }
        if (!ok || first) continue;
        // A range of another column is read by its own index.
        if (ranged && uint32_t(cols[neq]) != p->bind_cols.back()) continue;
        if (!best || ctr == p->index) best = std::move(r);
    }
    return best;
}

// ---- Datalog's rules (P6): order_literals, as datalog_engine.cpp had it before M5.

namespace {

class DlPlanner {
public:
    DlPlanner(const DlBlock& b, int delta_lit, bool in_aggregate, const std::vector<BExprP>& after)
        : b_(b), delta_lit_(delta_lit), in_agg_(in_aggregate), after_(after), uf_(size_t(b.width)), at_(size_t(b.width), -1),
          placed_(b.units.size(), false), used_(b.preds.size(), false)
    {
        for (int i = 0; i < b.width; i++) uf_[size_t(i)] = i;
        for (size_t i = 0; i < b.preds.size(); i++) {
            if (const auto [x, y] = merge(*b.preds[i]); x >= 0) {
                unite(x, y);
                used_[i] = true;
            }
        }
        plan_ = std::make_shared<Plan>();
        plan_->kind = PK::one;
    }

    Expected<DlPlanned> run()
    {
        while (true) {
            LOGOS_TRY(const bool any, ready_ones());
            if (any) continue;
            bool left = false;
            for (size_t u = 0; u < placed_.size(); u++) left |= !placed_[u];
            if (!left) break;
            const int best = choose();
            if (best < 0) return ungrounded();
            place_atom(size_t(best));
        }
        for (size_t i = 0; i < used_.size(); i++) {
            if (!used_[i]) return ungrounded();
        }
        DlPlanned r;
        r.plan = plan_;
        r.col.resize(size_t(b_.width));
        for (int c = 0; c < b_.width; c++) r.col[size_t(c)] = at_[size_t(find(c))];
        return r;
    }

private:
    const DlBlock& b_;
    const int delta_lit_;             // the literal read from the delta, first; -1: none
    bool in_agg_;
    const std::vector<BExprP>& after_;
    std::vector<int> uf_;           // the columns' classes: a variable's
    std::vector<int> at_;           // a class's column of the plan (-1 not bound)
    std::vector<bool> placed_, used_;
    PlanP plan_;
    std::vector<SqlType> types_;    // the plan's columns'

    static Expected<DlPlanned> ungrounded() { return make_error(ErrorCode::INVALID_ARGUMENT, "a rule's body has literals no order can ground"); }

    // `Col = Col` of Datalog's `=`: one variable's two columns.
    static std::pair<int, int> merge(const BExpr& e)
    {
        if (e.kind != BK::dl || e.dl != DlFn::eq || e.args.size() != 2) return {-1, -1};
        if (e.args[0]->kind != BK::column || e.args[1]->kind != BK::column) return {-1, -1};
        return {e.args[0]->index, e.args[1]->index};
    }

    int find(int c)
    {
        while (uf_[size_t(c)] != c) c = uf_[size_t(c)] = uf_[size_t(uf_[size_t(c)])];
        return c;
    }
    void unite(int a, int b) { uf_[size_t(find(a))] = find(b); }
    bool bound(int c) { return at_[size_t(find(c))] >= 0; }

    bool ready(const BExprP& e)
    {
        std::vector<int> s;
        slots_of(*e, s);
        return std::ranges::all_of(s, [&](int c) { return bound(c); });
    }

    BExprP here(const BExprP& e)
    {
        std::vector<int> map(size_t(b_.width), -1);
        for (int c = 0; c < b_.width; c++) map[size_t(c)] = at_[size_t(find(c))];
        return remap(e, map);
    }

    PlanP node(PK kind)
    {
        auto n = std::make_shared<Plan>();
        n->kind = kind;
        n->in = plan_;
        n->types = types_;
        return n;
    }

    int delta() const noexcept { return in_agg_ ? -1 : delta_lit_; }

    // Column `c`'s value appended to the plan's row: its class's, or (a class bound before:
    // a variable an assignment or an aggregate binds again) equal to it.
    void bind(int c, SqlType t, std::vector<std::pair<int, int>>& eqs)
    {
        const int root = find(c);
        const int now = int(types_.size());
        types_.push_back(t);
        if (at_[size_t(root)] >= 0) eqs.emplace_back(at_[size_t(root)], now);
        else at_[size_t(root)] = now;
    }

    void equal(const std::vector<std::pair<int, int>>& eqs)
    {
        for (auto [a, b]: eqs) {
            auto e = std::make_shared<BExpr>();
            e->kind = BK::dl;
            e->dl = DlFn::eq;
            e->type = SqlType{TypeId::boolean};
            for (int x: {a, b}) {
                auto c = std::make_shared<BExpr>();
                c->kind = BK::column;
                c->type = types_[size_t(x)];
                c->index = x;
                set_key(*c);
                e->args.push_back(c);
            }
            set_key(*e);
            auto f = node(PK::filter);
            f->pred = e;
            plan_ = f;
        }
    }

    // An unused predicate `column = value` of class `root`, its value bound: its index.
    int assigning(int root)
    {
        for (size_t i = 0; i < b_.preds.size(); i++) {
            if (used_[i]) continue;
            const BExpr& e = *b_.preds[i];
            if (e.kind != BK::dl || e.dl != DlFn::eq || e.args.size() != 2) continue;
            for (int side = 0; side < 2; side++) {
                const BExprP& c = e.args[size_t(side)];
                if (c->kind == BK::column && find(c->index) == root && ready(e.args[size_t(1 - side)])) return int(i) * 2 + side;
            }
        }
        return -1;
    }

    // Constraints, negations, assignments, ranges, aggregates whose values are bound.
    Expected<bool> ready_ones()
    {
        bool any = false;
        for (size_t i = 0; i < b_.preds.size(); i++) {
            if (used_[i] || !ready(b_.preds[i])) continue;
            auto f = node(PK::filter);
            f->pred = here(b_.preds[i]);
            plan_ = f;
            used_[i] = true;
            any = true;
        }
        for (size_t u = 0; u < b_.units.size(); u++) {
            const DlUnit& x = b_.units[u];
            if (placed_[u] || x.kind == DlUnit::Kind::atom) continue;
            switch (x.kind) {
                case DlUnit::Kind::negation: {
                    if (!std::ranges::all_of(x.fixed, [&](const auto& f) { return ready(f.second); })) continue;
                    auto n = node(PK::lookup);
                    n->rel = x.rel;
                    n->mode = LookupMode::anti;
                    for (const auto& [c, e]: x.fixed) {
                        n->key_cols.push_back(c);
                        n->exprs.push_back(here(e));
                    }
                    plan_ = n;
                    break;
                }
                case DlUnit::Kind::extend: {
                    if (!ready(x.exprs[0])) continue;
                    auto n = node(PK::extend);
                    n->exprs.push_back(here(x.exprs[0]));
                    std::vector<std::pair<int, int>> eqs;
                    bind(x.lo, n->exprs[0]->type, eqs);
                    n->types = types_;
                    plan_ = n;
                    equal(eqs);
                    break;
                }
                case DlUnit::Kind::range: {
                    if (!std::ranges::all_of(x.exprs, [&](const BExprP& e) { return ready(e); })) continue;
                    auto n = node(PK::range);
                    for (const auto& e: x.exprs) n->exprs.push_back(here(e));
                    std::vector<std::pair<int, int>> eqs;
                    bind(x.lo, x.types[0], eqs);
                    n->types = types_;
                    plan_ = n;
                    equal(eqs);
                    break;
                }
                case DlUnit::Kind::apply: {
                    if (!std::ranges::all_of(x.corr, [&](const BExprP& e) { return ready(e); })) continue;
                    // Its frame's values as the input row's columns (an expression's appended).
                    std::vector<int> frame;
                    for (const auto& e: x.corr) {
                        if (e->kind == BK::column) {
                            frame.push_back(at_[size_t(find(e->index))]);
                            continue;
                        }
                        auto n = node(PK::extend);
                        n->exprs.push_back(here(e));
                        frame.push_back(int(types_.size()));
                        types_.push_back(e->type);
                        n->types = types_;
                        plan_ = n;
                    }
                    LOGOS_TRY(PlanP sub, x.sub(frame));
                    auto n = node(PK::apply);
                    n->in2 = std::move(sub);
                    std::vector<std::pair<int, int>> eqs;
                    for (int c = x.lo; c < x.hi; c++) bind(c, x.types[size_t(c - x.lo)], eqs);
                    n->types = types_;
                    plan_ = n;
                    equal(eqs);
                    break;
                }
                case DlUnit::Kind::atom: break;
            }
            placed_[u] = true;
            any = true;
        }
        return any;
    }

    // The atom to read next: the delta's, else the one with the most bound columns.
    int choose()
    {
        int best = -1, best_bound = -1;
        for (size_t u = 0; u < b_.units.size(); u++) {
            const DlUnit& x = b_.units[u];
            if (placed_[u] || x.kind != DlUnit::Kind::atom) continue;
            if (!std::ranges::all_of(x.fixed, [&](const auto& f) { return ready(f.second); })) continue;
            int nb = int(x.fixed.size());
            for (int c = x.lo; c < x.hi; c++) nb += bound(c) || assigning(find(c)) >= 0;
            if (x.lit == delta()) return int(u);
            if (nb > best_bound) {
                best = int(u);
                best_bound = nb;
            }
        }
        return best;
    }

    // Whether class `root` is read after unit `self`.
    bool read_later(int root, size_t self)
    {
        auto reads = [&](const BExprP& e) {
            std::vector<int> s;
            slots_of(*e, s);
            return std::ranges::any_of(s, [&](int c) { return find(c) == root; });
        };
        for (const auto& e: after_) {
            if (reads(e)) return true;
        }
        for (size_t i = 0; i < b_.preds.size(); i++) {
            if (!used_[i] && reads(b_.preds[i])) return true;
        }
        for (size_t u = 0; u < b_.units.size(); u++) {
            if (placed_[u] || u == self) continue;
            const DlUnit& x = b_.units[u];
            for (int c = x.lo; c < x.hi; c++) {
                if (find(c) == root) return true;
            }
            for (const auto& f: x.fixed) {
                if (reads(f.second)) return true;
            }
            for (const auto& e: x.exprs) {
                if (reads(e)) return true;
            }
            for (const auto& e: x.corr) {
                if (reads(e)) return true;
            }
        }
        return false;
    }

    void place_atom(size_t u)
    {
        const DlUnit& x = b_.units[u];
        placed_[u] = true;
        auto n = node(PK::lookup);
        n->rel = x.rel;
        n->round = x.lit == delta() ? Round::fresh : Round::all;
        for (const auto& [c, e]: x.fixed) {
            n->key_cols.push_back(c);
            n->exprs.push_back(here(e));
        }
        std::map<int, uint32_t> first;   // a new class's first column in the atom
        std::vector<std::pair<int, uint32_t>> newly;
        for (int c = x.lo; c < x.hi; c++) {
            const uint32_t col = uint32_t(c - x.lo);
            const int root = find(c);
            if (at_[size_t(root)] >= 0) {
                n->key_cols.push_back(col);
                n->exprs.push_back(here(std::make_shared<BExpr>(BExpr{.kind = BK::column, .type = x.types[col], .index = c})));
                continue;
            }
            if (auto it = first.find(root); it != first.end()) {
                n->equal.emplace_back(it->second, col);
                continue;
            }
            if (const int a = assigning(root); a >= 0) {
                // `column = value`, the value bound: a key (an assignment before M5).
                used_[size_t(a / 2)] = true;
                n->key_cols.push_back(col);
                n->exprs.push_back(here(b_.preds[size_t(a / 2)]->args[size_t(1 - a % 2)]));
            }
            first.emplace(root, col);
            newly.emplace_back(root, col);
        }
        // The new columns read after it (a `_`'s none).
        std::vector<std::pair<int, uint32_t>> read;
        for (auto [root, c]: newly) {
            if (read_later(root, u)) read.emplace_back(root, c);
        }
        if (read.empty() && !in_agg_) {
            n->mode = LookupMode::semi;
        }
        else {
            for (auto [root, c]: read) {
                at_[size_t(root)] = int(types_.size());
                types_.push_back(x.rel->types()[c]);
                n->take.push_back(c);
            }
            n->types = types_;
        }
        plan_ = n;
    }
};

}   // namespace

Expected<DlPlanned> plan_dl_block(const DlBlock& b, int delta_lit, bool in_aggregate, const std::vector<BExprP>& after)
{
    return DlPlanner(b, delta_lit, in_aggregate, after).run();
}

}   // namespace memoria::sql
