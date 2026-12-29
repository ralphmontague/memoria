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

#include "parts.hpp"

#include "../analyze/scalar_ops.hpp"

#include <memoria/sql/errors.hpp>

#include <algorithm>
#include <format>
#include <functional>

namespace memoria::sql::views {

namespace {

// An expression that comes from other queries' columns has no more nodes than this: past it the inner query is computed by itself.
constexpr size_t MOST_NODES = 1024;
// The branches that one may become for its subqueries.
constexpr size_t MOST_CASES = 64;

constexpr std::string_view BY_REFRESH = "Without incremental = true the view is filled by REFRESH MATERIALIZED VIEW.";

std::string_view text_of(Not n)
{
    switch (n) {
        case Not::first: return "cannot have DISTINCT ON: which row is the first depends on their order";
        case Not::limit: return "cannot have LIMIT or OFFSET: which rows are left depends on their order, and a change of one moves the others";
        case Not::window: return "cannot have window functions";
        case Not::many: return "cannot have functions that return sets of rows";
        case Not::recursive: return "cannot have WITH RECURSIVE";
        case Not::system: return "cannot read a relation of the system: its rows are not told as they change";
    }
    return "";
}

bool returns_sets(std::string_view name)
{
    static constexpr std::string_view names[] = {
        "generate_series", "generate_subscripts", "unnest", "json_array_elements", "json_array_elements_text", "jsonb_array_elements",
        "jsonb_array_elements_text", "json_each", "json_each_text", "jsonb_each", "jsonb_each_text", "json_object_keys", "jsonb_object_keys",
        "jsonb_path_query", "jsonb_path_query_tz", "json_populate_recordset", "jsonb_populate_recordset", "json_to_recordset", "jsonb_to_recordset",
        "regexp_matches", "regexp_split_to_table", "string_to_table", "ts_debug", "ts_parse", "ts_stat", "ts_token_type"};
    return std::ranges::contains(names, name);
}

// Where a query has what is not taken: the first one, as it is written.
class Finder {
public:
    explicit Finder(Not what): what_(what) {}

    Pos find(QueryRef q)
    {
        look(q);
        return at_;
    }

private:
    Not what_;
    Pos at_{};

    void found(Not what, Pos at)
    {
        if (what == what_ && at && !at_) {
            at_ = at;
        }
    }

    void look(ExprRef e)
    {
        if (!e || at_) {
            return;
        }
        if (e.query()) {
            look(e.query());
        }
        if (e.over()) {
            found(Not::window, e.pos());
        }
        else if (e.kind() == EK::func && returns_sets(e.op())) {
            found(Not::many, e.pos());
        }
        for (const ExprRef a: e.args()) {
            look(a);
        }
        look(e.else_());
    }

    void look(RangeRef t)
    {
        if (!t || at_) {
            return;
        }
        switch (t.kind()) {
            case RangeKind::join:
                look(t.left());
                look(t.right());
                look(t.on());
                break;
            case RangeKind::function: found(Not::many, t.pos()); break;
            case RangeKind::subquery: look(t.query()); break;
            case RangeKind::table:
                if (t.schema() == "pg_catalog" || t.schema() == "information_schema" || t.name().starts_with("pg_")) {
                    found(Not::system, t.pos());
                }
                break;
            default: break;
        }
    }

    void look(QueryRef q)
    {
        if (!q || at_) {
            return;
        }
        for (const CteRef c: q.with()) {
            if (q.recursive()) {
                found(Not::recursive, c.pos());
            }
            look(c.query());
        }
        look(q.left());
        look(q.right());
        for (const ExprRef e: q.distinct_on()) {
            found(Not::first, e ? e.pos() : 0);
        }
        for (const ItemRef i: q.items()) {
            look(i.expr());
        }
        for (const RangeRef t: q.from()) {
            look(t);
        }
        look(q.where());
        for (const ExprRef e: q.group()) {
            look(e);
        }
        look(q.having());
        for (const ExprRef e: {q.limit(), q.offset()}) {
            if (e) {
                found(Not::limit, e.pos());
            }
        }
    }
};

size_t nodes(const SExpr& e, const std::vector<size_t>& columns)
{
    if (!e) {
        return 0;
    }
    if (e->get_kind() == BK::column) {
        return columns.empty() ? 1 : columns[size_t(e->get_index())];
    }
    size_t n = 1 + nodes(e->get_lhs(), columns) + nodes(e->get_else(), columns);
    const size_t mine = row_args(*e);
    for (size_t i = 0; i < e->get_args().size(); i++) {
        n += i < mine ? nodes(e->get_args()[i], columns) : 1;
    }
    for (const auto& a: e->get_items()) {
        n += nodes(a, columns);
    }
    return n;
}

// The interval that `e` is, whatever the row; none: it is not known here.
std::optional<Interval> constant_interval(const SExpr& e)
{
    if (e->get_type().id != TypeId::interval) {
        return std::nullopt;
    }
    if (e->get_kind() == BK::constant) {
        return e->get_val().null ? std::nullopt : std::optional(e->get_val().iv);
    }
    if (e->get_kind() != BK::call) {
        return std::nullopt;
    }
    const auto of = [&](size_t i) { return constant_interval(e->get_args()[i]); };
    const auto value = [](Expected<Interval> x) { return x ? std::optional(*x) : std::nullopt; };
    switch (e->get_fn()) {
        case Fn::iv_neg: {
            const auto a = of(0);
            return a ? value(interval_neg(*a)) : std::nullopt;
        }
        case Fn::iv_pl: case Fn::iv_mi: {
            const auto a = of(0), b = of(1);
            if (!a || !b) {
                return std::nullopt;
            }
            const auto more = e->get_fn() == Fn::iv_pl ? b : value(interval_neg(*b));
            return more ? value(interval_plus(*a, *more)) : std::nullopt;
        }
        case Fn::iv_mul: {
            const auto a = of(0);
            const SExpr& by = e->get_args()[1];
            return a && by->get_kind() == BK::constant && !by->get_val().null ? value(interval_mul(*a, by->get_val().f)) : std::nullopt;
        }
        default: return std::nullopt;
    }
}

bool is_now(const SExpr& e) { return e->get_kind() == BK::call && (e->get_fn() == Fn::now_fn || e->get_fn() == Fn::stmt_now); }

// Why the function has not the same value each time for the same arguments; empty: it has. Beside what immutable_expr says, which
// lets pass what the catalog's functions read, and what a session's settings change.
bool steady(const SExpr& e)
{
    const Fn fn = e->get_fn();
    switch (fn) {
        case Fn::description_fn: case Fn::pg_has_role: case Fn::has_privilege: case Fn::acl_default_fn: case Fn::pg_get_indexdef:
        case Fn::relation_is_updatable: case Fn::column_is_updatable: case Fn::trig: case Fn::partition_info: case Fn::pg_get_constraintdef:
        case Fn::pg_get_triggerdef: case Fn::function_result: case Fn::get_viewdef: case Fn::function_args: case Fn::is_other_temp_schema:
        case Fn::listening_channels: case Fn::serial_sequence: case Fn::set_domains: case Fn::branch_create: case Fn::branch_delete:
        case Fn::branch_checkout: case Fn::active_branch: case Fn::branch_reset: case Fn::reeve: case Fn::current_point: case Fn::backend_thread:
        case Fn::functiondef: case Fn::function_sqlbody: case Fn::trgm_similarity_op: case Fn::trgm_word_similarity_op:
        case Fn::trgm_word_similarity_commutator_op: case Fn::trgm_strict_word_similarity_op: case Fn::trgm_strict_word_similarity_commutator_op:
        case Fn::trgm_show_limit: case Fn::trgm_set_limit:
            return false;
        default: break;
    }
    const auto takes = [&](auto&& what) {
        return std::ranges::any_of(e->get_args(), [&](const SExpr& a) { return a && what(a->get_type().id == TypeId::array ? a->get_type().elem : a->get_type().id); });
    };
    // By the session's TimeZone.
    if (takes([](TypeId t) { return t == TypeId::timestamptz; })) {
        switch (fn) {
            case Fn::eq: case Fn::ne: case Fn::lt: case Fn::le: case Fn::gt: case Fn::ge: case Fn::coalesce: case Fn::nullif: case Fn::greatest:
            case Fn::least: case Fn::ts_mi: case Fn::isfinite_fn: case Fn::date_bin: case Fn::range_fn: case Fn::range_ctor: case Fn::multirange_ctor:
            case Fn::array_ctor: case Fn::subscript: case Fn::array_length: case Fn::cardinality: case Fn::array_append: case Fn::array_cat:
                break;
            case Fn::ts_pl_iv: case Fn::ts_mi_iv: {
                // A day or a month is another length by the zone.
                const auto by = constant_interval(e->get_args()[1]);
                return by && !by->days && !by->months && iv_finite(*by);
            }
            case Fn::timezone_fn:
                if (e->get_args().size() < 2) {
                    return false;
                }
                break;
            default: return false;
        }
    }
    // By its DateStyle.
    if (fn == Fn::concat || fn == Fn::concat_fn || fn == Fn::concat_ws || fn == Fn::format_fn || fn == Fn::quote_literal || fn == Fn::quote_nullable
        || fn == Fn::array_to_string) {
        return !takes([](TypeId t) { return t == TypeId::date || t == TypeId::time || t == TypeId::timestamp || t == TypeId::interval; });
    }
    return true;
}

}

namespace {

// `e` with what `by` gives in place of its nodes, from the top on; what has none of them is the node that it was.
template <typename Fn>
SExpr rewritten(const SExpr& e, Fn&& by)
{
    if (!e) {
        return e;
    }
    if (const auto other = by(e)) {
        return *other;
    }
    bool same = true;
    const auto next = [&](const SExpr& a) {
        auto x = rewritten(a, by);
        same = same && node_id(x) == node_id(a);
        return x;
    };
    const size_t mine = row_args(*e);
    std::vector<SExpr> args = e->get_args(), items = e->get_items();
    for (size_t i = 0; i < mine; i++) {
        args[i] = next(args[i]);
    }
    for (auto& a: items) {
        a = next(a);
    }
    auto lhs = next(e->get_lhs()), other = next(e->get_else());
    if (same) {
        return e;
    }
    auto c = clone(e);
    if (!args.empty()) {
        c->set_args(args);
    }
    if (!items.empty()) {
        c->set_items(items);
    }
    c->set_lhs(lhs);
    c->set_else(other);
    set_key(*c);
    return c;
}

template <typename Fn>
bool any_node(const SExpr& e, Fn&& is)
{
    if (!e) {
        return false;
    }
    if (is(e)) {
        return true;
    }
    const auto in = [&](const SExpr& a) { return any_node(a, is); };
    return std::ranges::any_of(e->get_args(), in) || std::ranges::any_of(e->get_items(), in) || in(e->get_lhs()) || in(e->get_else());
}

bool is_sub(const SExpr& e)
{
    const BK k = e->get_kind();
    return k == BK::exists || k == BK::scalar_sub || k == BK::in_sub || k == BK::array_sub;
}
bool has_sub(const SExpr& e) { return any_node(e, is_sub); }
bool reads_outer(const SExpr& e)
{
    return any_node(e, [](const SExpr& x) { return x->get_kind() == BK::outer; });
}

// All expressions of a branch but its outs.
template <typename Fn>
void each_inside(Branch& b, Fn&& fn)
{
    for (auto& e: b.conds) {
        fn(e);
    }
    for (Source& s: b.from) {
        for (auto& e: s.given) {
            fn(e);
        }
    }
    for (Match& m: b.matches) {
        for (auto& e: m.given) {
            fn(e);
        }
    }
}
bool reads_outer(const Branch& b)
{
    bool is = std::ranges::any_of(b.outs, [](const SExpr& e) { return reads_outer(e); });
    each_inside(const_cast<Branch&>(b), [&](const SExpr& e) { is = is || reads_outer(e); });
    return is;
}

SExpr null_of(const SqlType& t) { return constant(Value::null_of(t.id), t); }
SExpr truth(bool is) { return constant(Value::of_bool(is), SqlType{TypeId::boolean}); }
// Whether it has no value. IS NULL is true of a row whose fields all are NULL too.
SExpr is_null(const SExpr& e)
{
    const bool row = e->get_type().id == TypeId::record;
    auto x = mk(row ? BK::is_distinct : BK::is_null, SqlType{TypeId::boolean});
    x->set_args(row ? std::vector<SExpr>{e, null_of(e->get_type())} : std::vector<SExpr>{e});
    x->set_negated(row);
    set_key(*x);
    return x;
}
SExpr either(const std::vector<SExpr>& es)
{
    SExpr x;
    for (const auto& e: es) {
        x = x ? call(Fn::or_, SqlType{TypeId::boolean}, {x, e}) : e;
    }
    return x;
}
SExpr when(const SExpr& cond, const SExpr& then)
{
    auto x = mk(BK::case_, then->get_type());
    x->set_args({cond, then});
    set_key(*x);
    return x;
}

}

SExpr over(const SExpr& e, const std::vector<SExpr>& columns)
{
    return rewritten(e, [&](const SExpr& x) { return x->get_kind() == BK::column ? std::optional(columns[size_t(x->get_index())]) : std::nullopt; });
}

Unexpected Query::refused(std::string message, std::string_view detail, std::string_view hint, uint32_t at) const
{
    if (of_) {
        return sql_error_detail_hint("0A000", std::move(message), detail.empty() ? std::format("The view is \"{}\".", of_->view) : std::string(detail), hint);
    }
    auto e = sql_error_detail_hint("0A000", std::move(message), detail, hint);
    return at ? Unexpected(with_position(std::move(e.error()), at)) : std::move(e);
}

Unexpected Query::refused(Not what) const
{
    const Pos at = of_ ? Pos(0) : Finder(what).find(query_);
    return refused(std::format("an incremental materialized view {}", text_of(what)), of_ || at ? "" : "It is in a view that the query reads.",
                   what == Not::recursive ? "A Datalog view can be recursive and incremental: CREATE MATERIALIZED VIEW .. AS DATALOG." : BY_REFRESH, uint32_t(at));
}

Expected<std::unique_ptr<Query>> Query::read(StoreAccess& st, QueryRef q, std::optional<Of> of)
{
    std::unique_ptr<Query> is(new Query(st, q));
    if (of) {
        is->binder_.bind_as(of->owner);
    }
    is->of_ = std::move(of);
    is->binder_.check_populated = false;
    is->binder_.origin_pos = &is->places_;
    LOGOS_TRY(const auto r, is->binder_.bind_query(q));
    const BindScope in(is->binder_.document());
    LOGOS_TRY(auto bs, is->branches(r));
    is->close({.branches = std::move(bs), .types = r->get_types()});
    LOGOS_TRY_VOID(is->by_time());
    is->forget_unread();
    return is;
}

SExpr Query::outer_value(size_t i, const SqlType& t)
{
    auto x = mk(BK::outer, t);
    x->set_index(int(i));
    return x;
}

// The branch over the columns of what is asked, in place of its outer values: a source more. `shown`: they are its first outs.
void Query::ask(Branch& b, size_t asked, bool shown)
{
    const auto width = int(b.width());
    const std::vector<SqlType> types = parts[asked].types;
    b.from.push_back({.part = asked, .types = types});
    const auto of = [&](SExpr& e) {
        e = rewritten(e, [&](const SExpr& x) {
            return x->get_kind() == BK::outer ? std::optional(slot(width + x->get_index(), types[size_t(x->get_index())])) : std::nullopt;
        });
    };
    each_inside(b, of);
    std::ranges::for_each(b.outs, of);
    if (shown) {
        std::vector<SExpr> outs;
        for (size_t i = 0; i < types.size(); i++) {
            outs.push_back(slot(width + int(i), types[i]));
        }
        b.outs.insert(b.outs.begin(), outs.begin(), outs.end());
    }
}

// The different outer values that a subquery is computed for.
size_t Query::asked(Outer& o)
{
    if (o.asked) {
        return *o.asked;
    }
    Branch b = *o.branch;
    b.outs = *o.values;
    if (reads_outer(b)) {
        ask(b, asked(*o.up), false);
    }
    Part p{.kind = Part::different};
    for (const auto& e: b.outs) {
        p.types.push_back(e->get_type());
    }
    p.branches.push_back(std::move(b));
    parts.push_back(std::move(p));
    o.asked = parts.size() - 1;
    return *o.asked;
}

// What nobody reads is not computed, and a change of it is none.
void Query::forget_unread()
{
    std::vector<std::vector<uint8_t>> read;
    for (const Part& p: parts) {
        read.emplace_back(p.types.size());
    }
    read.back().assign(read.back().size(), 1);
    for (size_t i = parts.size(); i-- > 0;) {
        Part& p = parts[i];
        if (p.kind == Part::program) {
            for (const size_t t: p.tables) {
                read[t].assign(read[t].size(), 1);
            }
        }
        const size_t width = p.branches.empty() ? 0 : p.branches[0].outs.size();
        p.unread.assign(width, 0);
        if (p.kind == Part::rows) {
            for (size_t c = p.asked; c < width; c++) {
                p.unread[c] = !read[i][c];
            }
        }
        else if (p.kind == Part::groups && !p.sides) {
            const size_t first = p.asked + p.keys;
            std::vector<int> slots;
            for (size_t t = 0; t < p.totals.size(); t++) {
                Total& x = p.totals[t];
                x.unread = !read[i][first + t] && x.kind == Total::aggregate;        // the other one may be an error
                if (x.unread) {
                    continue;
                }
                if (x.kind == Total::single) {
                    slots.push_back(int(x.at));
                }
                for (const auto& e: {x.is.arg, x.is.arg2, x.is.filter, x.is.raw, x.is.raw2}) {
                    if (e) {
                        slots_of(*e, slots);
                    }
                }
                for (const auto* es: {&x.is.order, &x.is.direct}) {
                    for (const auto& e: *es) {
                        slots_of(*e, slots);
                    }
                }
            }
            for (size_t c = first; c < width; c++) {
                p.unread[c] = !std::ranges::contains(slots, int(c - first));
            }
        }
        for (auto* of: {&p.branches, &p.always}) {
            for (Branch& b: *of) {
                std::vector<int> slots;
                for (size_t c = 0; c < b.outs.size(); c++) {
                    if (p.unread[c]) {
                        b.outs[c] = null_of(b.outs[c]->get_type());
                    }
                    slots_of(*b.outs[c], slots);
                }
                each_inside(b, [&](const SExpr& e) { slots_of(*e, slots); });
                std::ranges::sort(slots);
                int first = 0;
                for (const Source& s: b.from) {
                    for (auto x = std::ranges::lower_bound(slots, first); !s.rid && x != slots.end() && *x < first + int(s.types.size()); ++x) {
                        read[s.part][size_t(*x - first)] = 1;
                    }
                    first += int(s.types.size());
                }
            }
        }
    }
}

// The part is one of the query. If something in it depends on outer values, it has them as its first columns, and rows for each of
// those that there are.
size_t Query::close(Part p)
{
    const auto reads = [](const Branch& b) { return reads_outer(b); };
    if (outer_ && (p.asked || std::ranges::any_of(p.branches, reads))) {
        const size_t d = asked(*outer_);
        for (auto* of: {&p.branches, &p.always}) {
            for (Branch& b: *of) {
                ask(b, d, true);
            }
        }
        p.asked = parts[d].types.size();
        p.types.insert(p.types.begin(), parts[d].types.begin(), parts[d].types.end());
    }
    parts.push_back(std::move(p));
    return parts.size() - 1;
}

Branch Query::of_part(size_t p)
{
    const std::vector<SqlType> types = parts[p].types;
    Branch b;
    b.from.push_back({.part = p, .types = types});
    for (size_t i = 0; i < types.size(); i++) {
        if (i < parts[p].asked) {
            b.from[0].given.push_back(outer_value(i, types[i]));
        }
        else {
            b.outs.push_back(slot(int(i), types[i]));
        }
    }
    return b;
}

Match Query::match(size_t part, size_t first, size_t count, bool absent)
{
    Match m{part, first, count, absent, {}};
    for (size_t i = 0; i < parts[part].asked; i++) {
        m.given.push_back(outer_value(i, parts[part].types[i]));
    }
    return m;
}

// The sources of `s` after those of `b`, with its conditions; its outs are over both then. `values`: what its outer values are, over
// b's columns.
void Query::beside(Branch& b, Branch& s, const std::vector<SExpr>* values)
{
    const auto width = int(b.width());
    const size_t n = b.from.size();
    const auto of = [&](SExpr& e) {
        e = rewritten(e, [&](const SExpr& x) -> std::optional<SExpr> {
            if (x->get_kind() == BK::column) {
                return width ? slot(x->get_index() + width, x->get_type()) : x;
            }
            return values && x->get_kind() == BK::outer ? std::optional((*values)[size_t(x->get_index())]) : std::nullopt;
        });
    };
    each_inside(s, of);
    std::ranges::for_each(s.outs, of);
    for (Source& x: s.from) {
        if (x.group_of) {
            *x.group_of += n;
        }
        b.from.push_back(std::move(x));
    }
    for (auto& c: s.conds) {
        b.conds.push_back(std::move(c));
    }
    for (Match& m: s.matches) {
        m.first += n;
        b.matches.push_back(std::move(m));
    }
    s.from.clear();
    s.conds.clear();
    s.matches.clear();
}

Expected<Branch> Query::one(std::vector<Branch> of, const std::vector<SqlType>& types)
{
    if (of.size() == 1) {
        return std::move(of[0]);
    }
    return of_part(close({.branches = std::move(of), .types = types}));
}

// What there is in `e` that rules cannot say.
Expected<void> Query::check(const SExpr& e) const
{
    if (!e) {
        return {};
    }
    const auto here = [&](std::string message, std::string_view detail) {
        const auto at = places_.find(node_id(e));
        return refused(std::move(message), detail, BY_REFRESH, at == places_.end() ? 0 : at->second);
    };
    switch (e->get_kind()) {
        case BK::outer: return {};
        case BK::srf: return refused(Not::many);
        case BK::window: return refused(Not::window);
        case BK::param: return sql_error("0A000", "materialized views may not be defined using bound parameters");
        case BK::call:
            if (e->get_fn() == Fn::user) {
                return here(std::format("an incremental materialized view cannot call a user function yet: {}()", e->get_ufn()->name), "");
            }
            if (is_now(e)) {
                const auto at = places_.find(node_id(e));
                return refused("an incremental materialized view cannot have now() but in a condition that compares it with a time of the row",
                               e->get_type().id == TypeId::timestamptz ? "The condition stands alone or beside others by AND, and says <, <=, > or >=."
                                                                       : "What day it is depends on the time zone, and a view has none.",
                               "For example: WHERE at > now() - interval '1 hour'.", at == places_.end() ? 0 : at->second);
            }
            break;
        default: break;
    }
    // The innermost one that is not steady is named: its arguments first.
    for (const auto& a: e->get_args()) {
        LOGOS_TRY_VOID(check(a));
    }
    LOGOS_TRY_VOID(check(e->get_lhs()));
    LOGOS_TRY_VOID(check(e->get_else()));
    for (const auto& a: e->get_items()) {
        LOGOS_TRY_VOID(check(a));
    }
    if (is_sub(e)) {
        return {};                               // its query is looked at by itself
    }
    const SExpr alone = has_sub(e) ? rewritten(e, [](const SExpr& x) { return is_sub(x) ? std::optional(null_of(x->get_type())) : std::nullopt; }) : e;
    if (!immutable_expr(alone) || (e->get_kind() == BK::call && !steady(e))) {
        return here("an incremental materialized view cannot have an expression whose value is not of its arguments alone",
                    "Its value may be another by the time, by the session's settings or by the catalog, while no table changes.");
    }
    if (e->get_kind() == BK::cast && e->get_args()[0]->get_type().id == TypeId::enum_ && e->get_type().id != TypeId::enum_) {
        return here("an incremental materialized view cannot have the text of an enum's value", "ALTER TYPE .. RENAME VALUE would change it, while no table changes.");
    }
    return {};
}

// ---- The time (docs/sql-views-time-design.md)

int64_t come_by(int64_t time, int64_t shift) noexcept
{
    int64_t at;
    if (__builtin_add_overflow(time, shift, &at)) {
        at = shift < 0 ? TS_NOBEGIN : TS_NOEND;
    }
    return std::clamp(at, TS_NOBEGIN + 1, TS_NOEND - 1);         // no time comes to the infinite ones
}

namespace {

bool has_now(const SExpr& e) { return any_node(e, is_now); }

// The microseconds of an interval that is the same each day; none: it is not a constant, or it has months.
std::optional<int64_t> micros(const SExpr& e)
{
    const auto iv = constant_interval(e);
    int64_t days, all;
    if (!iv || iv->months || !iv_finite(*iv) || __builtin_mul_overflow(int64_t(iv->days), USECS_PER_DAY, &days) || __builtin_add_overflow(iv->us, days, &all)) {
        return std::nullopt;
    }
    return all;
}

bool moves(const SExpr& e) { return e->get_kind() == BK::call && (e->get_fn() == Fn::ts_pl_iv || e->get_fn() == Fn::ts_mi_iv); }

// `e` without the constant intervals that are added to it: `by` has them.
Expected<SExpr> unmoved(const SExpr& e, int64_t& by)
{
    SExpr x = e;
    while (moves(x)) {
        const auto us = micros(x->get_args()[1]);
        if (!us) {
            break;
        }
        const bool over = x->get_fn() == Fn::ts_pl_iv ? __builtin_add_overflow(by, *us, &by) : __builtin_sub_overflow(by, *us, &by);
        if (over) {
            return sql_error("22008", "interval out of range");
        }
        x = x->get_args()[0];
    }
    return x;
}

bool is_present(const SExpr& e) { return e->get_kind() == BK::call && e->get_fn() == Fn::now_fn && e->get_type().id == TypeId::timestamptz; }

}

Expected<std::optional<Query::Timed>> Query::timed(const SExpr& c) const
{
    if (c->get_kind() != BK::call || c->get_args().size() != 2) {
        return std::nullopt;
    }
    Fn fn = c->get_fn();
    if (fn != Fn::lt && fn != Fn::le && fn != Fn::gt && fn != Fn::ge) {
        return std::nullopt;
    }
    const auto turned = [](Fn f) { return f == Fn::lt ? Fn::gt : f == Fn::gt ? Fn::lt : f == Fn::le ? Fn::ge : Fn::le; };
    SExpr a = c->get_args()[0], b = c->get_args()[1];
    int64_t left = 0, right = 0;                 // a + left OP b + right
    if (a->get_type().id == TypeId::interval && b->get_type().id == TypeId::interval) {
        // The difference to a time and an interval: x - y < i.
        if (micros(a)) {
            std::swap(a, b);
            fn = turned(fn);
        }
        const auto i = micros(b);
        if (!i || a->get_kind() != BK::call || a->get_fn() != Fn::ts_mi || a->get_args()[0]->get_type().id != TypeId::timestamptz) {
            return std::nullopt;
        }
        right = *i;
        const std::vector<SExpr> xy = a->get_args();
        a = xy[0];
        b = xy[1];
    }
    if (a->get_type().id != TypeId::timestamptz || b->get_type().id != TypeId::timestamptz) {
        return std::nullopt;
    }
    LOGOS_TRY(a, unmoved(a, left));
    LOGOS_TRY(b, unmoved(b, right));
    if (is_present(a)) {
        std::swap(a, b);
        std::swap(left, right);
        fn = turned(fn);
    }
    if (!is_present(b) || has_now(a)) {
        return std::nullopt;
    }
    Timed t{a, {}};
    int64_t& shift = t.due.shift;
    // a > now + shift: until then; a <= now + shift: from then on.
    t.due.until = fn == Fn::gt || fn == Fn::ge;
    if (__builtin_sub_overflow(right, left, &shift) || ((fn == Fn::ge || fn == Fn::lt) && __builtin_sub_overflow(shift, 1, &shift))) {
        return sql_error("22008", "interval out of range");
    }
    return t;
}

// Those of WHERE, ON and HAVING.
Expected<void> Query::check_conditions(const SExpr& pred) const
{
    std::vector<SExpr> all;
    conjuncts_of<SExpr>(pred, all);
    for (const auto& c: all) {
        if (!has_now(c)) {
            LOGOS_TRY_VOID(check(c));
            continue;
        }
        LOGOS_TRY(const auto t, timed(c));
        // A cast between the two kinds of a time is by the session's zone.
        SExpr zoneless;
        any_node(t ? t->moment : c, [&](const SExpr& e) {
            const auto id = [&](size_t i) { return i ? e->get_args()[0]->get_type().id : e->get_type().id; };
            const auto one = [](TypeId x) { return x == TypeId::timestamptz; };
            const auto other = [](TypeId x) { return x == TypeId::timestamp || x == TypeId::date; };
            if (!zoneless && e->get_kind() == BK::cast && ((one(id(0)) && other(id(1))) || (other(id(0)) && one(id(1))))) {
                zoneless = e;
            }
            return false;
        });
        if (zoneless) {
            const auto of = [&](const SExpr& e) { return places_.find(node_id(e)); };
            auto at = of(zoneless);
            at = at == places_.end() ? of(c) : at;
            return refused("an incremental materialized view cannot compare now() with a time without time zone",
                           "Which moment it is depends on the time zone, and a view has none.",
                           "Say the zone: WHERE at AT TIME ZONE 'UTC' > now().", at == places_.end() ? 0 : at->second);
        }
        if (t) {
            LOGOS_TRY_VOID(check(t->moment));
            continue;
        }
        // An interval with months, or one of the row; else a use that check() names.
        SExpr bad;
        any_node(c, [&](const SExpr& e) {
            if (!bad && moves(e) && has_now(e->get_args()[0])) {
                bad = micros(e->get_args()[1]) ? bad : e;
            }
            return false;
        });
        if (bad) {
            const auto at = places_.find(node_id(bad));
            const auto iv = constant_interval(bad->get_args()[1]);
            const uint32_t place = at == places_.end() ? 0 : at->second;
            if (iv && iv->months) {
                return refused("an incremental materialized view cannot add months to now()", "They are of different lengths: a row would come in twice.",
                               "Say how many days: interval '30 days'.", place);
            }
            return refused("an incremental materialized view cannot add to now() an interval that is not the same for all rows", "",
                           "Add it on the other side, to the row's time: WHERE at + lasts > now().", place);
        }
        LOGOS_TRY_VOID(check(c));
        return refused("an incremental materialized view cannot have this condition with now()", "", "For example: WHERE at > now() - interval '1 hour'.", 0);
    }
    return {};
}

namespace {

SExpr is_there(const SExpr& e)
{
    auto x = mk(BK::is_null, SqlType{TypeId::boolean});
    x->set_args({e});
    x->set_negated(true);
    set_key(*x);
    return x;
}

bool same_exprs(const std::vector<SExpr>& a, const std::vector<SExpr>& b)
{
    return std::ranges::equal(a, b, [](const SExpr& x, const SExpr& y) { return same_node(*x, *y); });
}
bool same_branch(const Branch& a, const Branch& b)
{
    return std::ranges::equal(a.from, b.from, [](const Source& x, const Source& y) {
        return x.rid == y.rid && x.part == y.part && x.group_of == y.group_of && same_exprs(x.given, y.given);
    }) && same_exprs(a.conds, b.conds) && same_exprs(a.outs, b.outs);
}

}

// The moments that the rows of `b` have: of those of its sources that these are computed from, with the conditions that are of them alone.
size_t Query::moments_of(const Branch& b, const Timed& t)
{
    std::vector<size_t> source;                  // of a column
    for (size_t s = 0; s < b.from.size(); s++) {
        source.insert(source.end(), b.from[s].types.size(), s);
    }
    std::vector<uint8_t> in(b.from.size());
    std::vector<size_t> todo;
    const auto need = [&](size_t s) {
        if (!in[s]) {
            in[s] = 1;
            todo.push_back(s);
        }
    };
    const auto read_by = [&](const SExpr& e) {
        std::vector<int> slots;
        slots_of(*e, slots);
        return slots;
    };
    const auto need_all = [&](const SExpr& e) {
        for (const int x: read_by(e)) {
            need(source[size_t(x)]);
        }
    };
    need_all(t.moment);
    while (!todo.empty()) {
        const Source& s = b.from[todo.back()];
        todo.pop_back();
        std::ranges::for_each(s.given, need_all);
        if (s.group_of) {
            need(*s.group_of);
        }
    }
    Branch m;
    std::vector<SExpr> columns(source.size());
    std::vector<size_t> place(b.from.size());
    size_t from = 0, to = 0;
    for (size_t s = 0; s < b.from.size(); s++) {
        const auto& types = b.from[s].types;
        for (size_t c = 0; c < types.size() && in[s]; c++) {
            columns[from + c] = slot(int(to++), types[c]);
        }
        from += types.size();
        if (in[s]) {
            place[s] = m.from.size();
            m.from.push_back(b.from[s]);
        }
    }
    for (Source& s: m.from) {
        for (auto& g: s.given) {
            g = over(g, columns);
        }
        if (s.group_of) {
            s.group_of = place[*s.group_of];
        }
    }
    for (const auto& c: b.conds) {
        const auto slots = read_by(c);
        if (!slots.empty() && std::ranges::all_of(slots, [&](int x) { return in[source[size_t(x)]]; })) {
            m.conds.push_back(over(c, columns));
        }
    }
    m.outs.push_back(over(t.moment, columns));
    m.conds.push_back(is_there(m.outs[0]));
    // A branch may have been copied: for those rows of an outer join that have others, and for those that have none.
    for (size_t p = 0; p < parts.size(); p++) {
        if (parts[p].kind == Part::moments && parts[p].due == t.due && same_branch(parts[p].branches[0], m)) {
            return p;
        }
    }
    Part p{.kind = Part::moments, .types = {SqlType{TypeId::timestamptz}}, .due = t.due};
    p.branches.push_back(std::move(m));
    parts.push_back(std::move(p));
    return parts.size() - 1;
}

// A condition with the time is a source more, the moments that are open, and an equality with it.
Expected<void> Query::by_time()
{
    const auto timely = [](const Part& p) {
        const auto has = [](const Branch& b) { return std::ranges::any_of(b.conds, has_now); };
        return std::ranges::any_of(p.branches, has) || std::ranges::any_of(p.always, has);
    };
    if (std::ranges::none_of(parts, timely)) {
        return {};
    }
    std::vector<size_t> now;                     // where a part is
    for (Part& p: std::exchange(parts, {})) {
        for (size_t& t: p.tables) {
            t = now[t];
        }
        for (auto* of: {&p.branches, &p.always}) {
            for (Branch& b: *of) {
                for (Source& s: b.from) {
                    s.part = s.rid ? s.part : now[s.part];
                }
                for (Match& m: b.matches) {
                    m.part = now[m.part];
                }
                std::vector<SExpr> of_time;
                std::erase_if(b.conds, [&](const SExpr& c) {
                    const bool is = has_now(c);
                    if (is) {
                        of_time.push_back(c);
                    }
                    return is;
                });
                std::vector<std::pair<size_t, SExpr>> open;
                for (const auto& c: of_time) {
                    LOGOS_TRY(const auto t, timed(c));
                    if (!t) {
                        return sql_error("XX000", "a condition with now() that is no comparison with it any more");
                    }
                    open.emplace_back(moments_of(b, *t), t->moment);
                }
                for (const auto& [part, moment]: open) {
                    const SqlType type{TypeId::timestamptz};
                    auto is = slot(int(b.width()), type);
                    b.from.push_back({.part = part, .types = {type}});
                    b.conds.push_back(call(Fn::eq, SqlType{TypeId::boolean}, {is, moment}));
                }
            }
        }
        parts.push_back(std::move(p));
        now.push_back(parts.size() - 1);
    }
    return {};
}

// `e`, that is over the outs of `b`, over the columns of what `b` reads.
Expected<SExpr> Query::placed(const SExpr& e, Branch& b)
{
    std::vector<size_t> sizes;
    for (const auto& o: b.outs) {
        sizes.push_back(nodes(o, {}));
    }
    if (nodes(e, sizes) > MOST_NODES && !kept_) {
        std::vector<SqlType> types;
        for (const auto& o: b.outs) {
            types.push_back(o->get_type());
        }
        std::vector<Branch> of;
        of.push_back(std::move(b));
        b = of_part(close({.branches = std::move(of), .types = std::move(types)}));
    }
    return over(e, b.outs);
}

// ---- Subqueries in expressions

// Whether there is just one row of it, for each outer value.
namespace {
bool one_row(const Branch& b, const std::vector<Part>& parts)
{
    return b.conds.empty() && b.matches.empty() && std::ranges::all_of(b.from, [&](const Source& s) {
        return !s.rid && parts[s.part].kind == Part::groups && parts[s.part].keys == 0 && !parts[s.part].always.empty();
    });
}
}

// The value of a subquery that has one, over the columns of `b`: what it is computed into is a source more.
Expected<SExpr> Query::value_of(Branch& b, const SExpr& e)
{
    const std::vector<SExpr> values = e->get_args();
    RExpr r = e->get_sub();
    const bool array = e->get_kind() == BK::array_sub;
    Branch s;
    {
        const Inside in(*this, b, values);
        Part p{.kind = Part::groups};
        Total t;
        t.type = e->get_type();
        // ORDER BY says the order of an array's elements.
        SAgg& a = t.is;
        std::vector<int> shown{0};
        if (array) {
            a.fn = AggFn::array_agg;
            a.type = e->get_type();
            if (r->get_kind() == PK::project && r->get_in()->get_kind() == PK::sort) {
                const auto x = r->get_exprs()[0];
                if (x->get_kind() == BK::column) {
                    shown[0] = x->get_index();
                    r = r->get_in();
                }
            }
            if (r->get_kind() == PK::sort) {
                const auto ref = r.ref();
                const auto k = ref.get_if<l4ir::TopK::Ref>();
                if (!k->limit() && !k->offset()) {
                    const auto desc = k->desc(), first = k->nulls_first();
                    for (size_t i = 0; i < r->get_exprs().size(); i++) {
                        a.order.push_back(r->get_exprs()[i]);
                        a.desc.push_back(desc && (*desc)[i]);
                        a.nulls_first.push_back(first && (*first)[i]);
                    }
                }
            }
        }
        const std::vector<SqlType> types = r->get_types();
        LOGOS_TRY(auto bs, branches(r));
        if (!array && bs.size() == 1 && one_row(bs[0], parts)) {
            s = std::move(bs[0]);
        }
        else {
            for (Branch& x: bs) {
                x.outs.resize(std::max(size_t(shown[0]) + 1, a.order.empty() ? 1 : x.outs.size()));
            }
            t.kind = array ? Total::aggregate : Total::single;
            if (array) {
                a.arg = slot(shown[0], types[size_t(shown[0])]);
            }
            p.branches = std::move(bs);
            p.always.emplace_back();
            p.types.push_back(t.type);
            p.totals.push_back(std::move(t));
            s = of_part(close(std::move(p)));
        }
    }
    beside(b, s, &values);
    auto x = s.outs[0];
    if (array) {
        x = call(Fn::coalesce, e->get_type(), {x, constant(Value::of_text(TypeId::array, pool->keep(ArrayBuilder(e->get_type().elem).finish())), e->get_type())});
    }
    return x;
}

Expected<Query::Tests> Query::tests_of(const Branch& b, const SExpr& e)
{
    Tests t;
    t.negated = e->get_negated();
    const std::vector<SExpr> values = e->get_args();
    std::vector<Branch> bs;
    // What of it has a NULL, and whether it has a row at all: by themselves, where they are the same for all outer rows. A match with
    // all its rows would look at each of them.
    std::vector<Branch> nulls, any;
    const bool in = e->get_kind() == BK::in_sub, row = in && !e->get_items().empty();
    const std::vector<SExpr> xs = row ? std::vector<SExpr>(e->get_items()) : in ? std::vector<SExpr>{e->get_lhs()} : std::vector<SExpr>{};
    {
        const Inside inside(*this, b, values);
        LOGOS_TRY(bs, branches(e->get_sub()));
        const auto apart = [&](const Branch& s, const SExpr& cond, bool outs) -> Branch {
            Branch x = s;
            if (cond) {
                x.conds.push_back(cond);
            }
            if (!outs) {
                x.outs.clear();
            }
            if (reads_outer(x)) {
                return x;
            }
            Part p{.kind = Part::different};
            for (const auto& o: x.outs) {
                p.types.push_back(o->get_type());
            }
            p.branches.push_back(std::move(x));
            return of_part(close(std::move(p)));
        };
        for (const Branch& s: bs) {
            if (!in) {
                continue;
            }
            std::vector<SExpr> is;
            for (const auto& o: s.outs) {
                is.push_back(is_null(o));
            }
            nulls.push_back(apart(s, either(is), row));
            any.push_back(apart(s, {}, row));
        }
    }
    const auto compared = [&](const Branch& s) {
        SExpr all;
        for (size_t i = 0; i < xs.size(); i++) {
            auto c = call(e->get_flag() ? e->get_fn() : Fn::eq, SqlType{TypeId::boolean}, {xs[i], s.outs[i]});
            c->set_coll(e->get_coll());
            set_key(*c);
            all = all ? call(Fn::and_, SqlType{TypeId::boolean}, {all, c}) : c;
        }
        return all;
    };
    // x op ALL is that there is none for which it is not so.
    const bool all = e->get_flag() && e->get_negated();
    const auto add = [&](std::vector<Branch>& to, Branch s, const std::function<void(Branch&, const Branch&)>& conds) {
        Branch x = b;
        x.outs.clear();
        beside(x, s, &values);
        conds(x, s);
        to.push_back(std::move(x));
    };
    for (Branch& s: bs) {
        add(t.yes, std::move(s), [&](Branch& x, const Branch& of) {
            if (!in) {
                return;
            }
            const auto c = compared(of);
            if (all) {
                x.conds.push_back(call(Fn::not_, SqlType{TypeId::boolean}, {c}));
                return;
            }
            conjuncts_of<SExpr>(c, x.conds);
        });
    }
    std::vector<SExpr> none;
    for (const auto& x: xs) {
        none.push_back(is_null(x));
    }
    const auto unknown = [&](Branch& x, const Branch& of) {
        if (row) {
            x.conds.push_back(is_null(compared(of)));
        }
    };
    for (Branch& s: nulls) {
        add(t.unknown, std::move(s), unknown);
    }
    for (Branch& s: any) {
        add(t.unknown, std::move(s), [&](Branch& x, const Branch& of) {
            x.conds.push_back(either(none));
            unknown(x, of);
        });
    }
    return t;
}

// The part that has the identities of these sources of the branches.
size_t Query::matching(std::vector<Branch> of, size_t first, size_t count)
{
    for (Branch& b: of) {
        b.outs.clear();
    }
    return close({.kind = Part::matches, .branches = std::move(of), .first = first, .count = count});
}

// The branch with values in place of the subqueries of `xs`, that are over what it reads: one for each case that there may be.
Expected<void> Query::lifted(Branch b, std::vector<SExpr> xs, std::vector<Case>& out)
{
    SExpr sub;
    const std::function<void(const SExpr&)> find = [&](const SExpr& e) {
        if (!e || sub) {
            return;
        }
        for (const auto& a: e->get_args()) {
            find(a);
        }
        for (const auto& a: e->get_items()) {
            find(a);
        }
        find(e->get_lhs());
        find(e->get_else());
        if (!sub && is_sub(e)) {
            sub = e;
        }
    };
    std::ranges::for_each(xs, find);
    if (!sub) {
        if (out.size() == MOST_CASES) {
            return refused("an incremental materialized view cannot have so many subqueries in one expression", "", BY_REFRESH, 0);
        }
        out.push_back({std::move(b), std::move(xs)});
        return {};
    }
    const auto with = [&](const SExpr& value) {
        std::vector<SExpr> r;
        for (const auto& x: xs) {
            r.push_back(rewritten(x, [&](const SExpr& n) { return node_id(n) == node_id(sub) ? std::optional(value) : std::nullopt; }));
        }
        return r;
    };
    if (sub->get_kind() == BK::scalar_sub || sub->get_kind() == BK::array_sub) {
        LOGOS_TRY(const auto value, value_of(b, sub));
        return lifted(std::move(b), with(value), out);
    }
    LOGOS_TRY(auto t, tests_of(b, sub));
    const size_t n = b.from.size();
    const size_t yes = matching(std::move(t.yes), 0, n);
    Branch is = b, no = b;
    is.matches.push_back(match(yes, 0, n, false));
    no.matches.push_back(match(yes, 0, n, true));
    LOGOS_TRY_VOID(lifted(std::move(is), with(truth(!t.negated)), out));
    if (!t.unknown.empty()) {
        const size_t unknown = matching(std::move(t.unknown), 0, n);
        Branch null = no;
        null.matches.push_back(match(unknown, 0, n, false));
        no.matches.push_back(match(unknown, 0, n, true));
        LOGOS_TRY_VOID(lifted(std::move(null), with(null_of(SqlType{TypeId::boolean})), out));
    }
    return lifted(std::move(no), with(truth(t.negated)), out);
}

// The branch where these hold, that are over its outs.
Expected<std::vector<Branch>> Query::filtered(Branch b, const std::vector<SExpr>& conds)
{
    std::vector<SExpr> later;
    for (const auto& c: conds) {
        if (has_sub(c)) {
            later.push_back(c);
            continue;
        }
        LOGOS_TRY(auto x, placed(c, b));
        b.conds.push_back(std::move(x));
    }
    std::vector<Branch> now;
    now.push_back(std::move(b));
    for (const auto& c: later) {
        std::vector<Branch> next;
        for (Branch& of: now) {
            LOGOS_TRY(auto x, placed(c, of));
            bool is = true;
            SExpr e = x;
            while (e->get_kind() == BK::call && e->get_fn() == Fn::not_) {
                e = e->get_args()[0];
                is = !is;
            }
            const auto deeper = [](const SExpr& a) { return a && has_sub(a); };
            const bool alone = (e->get_kind() == BK::exists || e->get_kind() == BK::in_sub) && !deeper(e->get_lhs()) && std::ranges::none_of(e->get_items(), deeper)
                               && std::ranges::none_of(e->get_args(), deeper);
            if (alone) {
                // One match says it: that there is a row, or that there is none, nor one that may be.
                LOGOS_TRY(auto t, tests_of(of, e));
                const bool wanted = is != t.negated;
                auto tests = std::move(t.yes);
                if (!wanted) {
                    std::ranges::move(t.unknown, std::back_inserter(tests));
                }
                const size_t n = of.from.size();
                of.matches.push_back(match(matching(std::move(tests), 0, n), 0, n, !wanted));
                next.push_back(std::move(of));
                continue;
            }
            std::vector<Case> cases;
            LOGOS_TRY_VOID(lifted(std::move(of), {x}, cases));
            for (Case& k: cases) {
                k.b.conds.push_back(k.xs[0]);
                next.push_back(std::move(k.b));
            }
        }
        if (next.size() > MOST_CASES) {
            return refused("an incremental materialized view cannot have so many subqueries in its conditions", "", BY_REFRESH, 0);
        }
        now = std::move(next);
    }
    return now;
}

// The branch with these for its outs.
Expected<std::vector<Branch>> Query::projected(Branch b, const std::vector<SExpr>& exprs)
{
    std::vector<SExpr> outs;
    size_t before = parts.size();
    for (size_t i = 0; i < exprs.size(); i++) {
        LOGOS_TRY(auto x, placed(exprs[i], b));
        if (parts.size() != before) {
            // What is under them is a part now: from the first one again.
            before = parts.size();
            outs.clear();
            i = size_t(-1);
            continue;
        }
        outs.push_back(std::move(x));
    }
    std::vector<Branch> r;
    if (std::ranges::none_of(outs, has_sub)) {
        b.outs = std::move(outs);
        r.push_back(std::move(b));
        return r;
    }
    std::vector<Case> cases;
    LOGOS_TRY_VOID(lifted(std::move(b), std::move(outs), cases));
    for (Case& c: cases) {
        c.b.outs = std::move(c.xs);
        r.push_back(std::move(c.b));
    }
    return r;
}

// ---- Relations

Expected<std::vector<Branch>> Query::branches(const RExpr& r)
{
    std::vector<Branch> out;
    const auto ref = r.ref();
    switch (r->get_kind()) {
        case PK::one: out.emplace_back(); return out;
        case PK::values:
            for (const auto& row: r->get_rows()) {
                for (const auto& e: row) {
                    LOGOS_TRY_VOID(check(e));
                }
                LOGOS_TRY(auto bs, projected({}, row));
                std::ranges::move(bs, std::back_inserter(out));
            }
            return out;
        case PK::scan: {
            const auto g = ref.get_if<l4ir::Get::Ref>();
            const Table& t = *r.doc()->env().tables.at(*g->table());
            Branch b;
            b.from.push_back({.rid = t.oid, .types = r->get_types()});
            for (size_t i = 0; i < r->get_types().size(); i++) {
                b.outs.push_back(slot(int(i), r->get_types()[i]));
            }
            out.push_back(std::move(b));
            return out;
        }
        case PK::external: return refused(Not::system);
        case PK::filter: {
            LOGOS_TRY_VOID(check_conditions(r->get_pred()));
            LOGOS_TRY(auto in, branches(r->get_in()));
            std::vector<SExpr> all;
            conjuncts_of<SExpr>(r->get_pred(), all);
            for (auto& b: in) {
                LOGOS_TRY(auto bs, filtered(std::move(b), all));
                std::ranges::move(bs, std::back_inserter(out));
            }
            return out;
        }
        case PK::project: {
            for (const auto& e: r->get_exprs()) {
                LOGOS_TRY_VOID(check(e));
            }
            LOGOS_TRY(auto in, branches(r->get_in()));
            const std::vector<SExpr> exprs = r->get_exprs();
            for (auto& b: in) {
                LOGOS_TRY(auto bs, projected(std::move(b), exprs));
                std::ranges::move(bs, std::back_inserter(out));
            }
            return out;
        }
        case PK::join: return joined(r);
        case PK::lateral: return lateral(r);
        case PK::setop: return sides(r);
        case PK::sort:
        case PK::limit: {
            const auto t = ref.get_if<l4ir::TopK::Ref>();
            if (t->limit() || t->offset()) {
                return refused(Not::limit);
            }
            return branches(r->get_in());                      // a table has no order
        }
        case PK::program: {
            Part p{.kind = Part::program};
            const auto x = ref.get_if<l4ir::Program::Ref>();
            p.text = std::string(x->text());
            p.types = r->get_types();
            for (const auto& in: r->get_inputs()) {
                LOGOS_TRY(auto bs, branches(in));
                p.tables.push_back(close({.kind = Part::set, .branches = std::move(bs), .types = in->get_types()}));
            }
            parts.push_back(std::move(p));
            out.push_back(of_part(parts.size() - 1));
            return out;
        }
        case PK::aggregate: return grouped(r);
        case PK::distinct: {
            if (!r->get_exprs().empty()) {
                return refused(Not::first);
            }
            LOGOS_TRY(auto bs, branches(r->get_in()));
            out.push_back(of_part(close({.kind = Part::groups, .branches = std::move(bs), .types = r->get_types(), .keys = r->get_types().size()})));
            return out;
        }
        case PK::window: return refused(Not::window);
        case PK::project_set:
        case PK::range: return refused(Not::many);
        case PK::recursive:
        case PK::worktable: return refused(Not::recursive);
        default: return sql_error("0A000", "an incremental materialized view cannot have this query yet");
    }
}

Expected<std::vector<Branch>> Query::sides(const RExpr& r)
{
    const auto ref = r.ref();
    const auto s = ref.get_if<l4ir::SetOp::Ref>();
    const auto op = SetOp(s->op());
    const bool all = s->all().value_or(0);
    LOGOS_TRY(auto out, branches(r->get_in()));
    LOGOS_TRY(auto more, branches(r->get_in2()));
    const std::vector<SqlType> types = r->get_types();
    Part p{.kind = Part::groups, .types = types, .keys = types.size()};
    if (op != SetOp::union_) {
        const SqlType side{TypeId::int4};
        for (auto* of: {&out, &more}) {
            for (Branch& b: *of) {
                b.outs.push_back(constant(Value::of_int(TypeId::int4, of == &more), side));
            }
        }
        p.sides = std::pair(op, all);
    }
    std::ranges::move(more, std::back_inserter(out));
    if (op == SetOp::union_ && all) {
        return out;
    }
    p.branches = std::move(out);
    std::vector<Branch> is;
    is.push_back(of_part(close(std::move(p))));
    return is;
}

namespace {

// Whether a group's value of it is made of what each row adds, without looking at the other rows. Else the row engine computes it from all.
bool by_parts(const SAgg& a)
{
    if (!a.direct.empty()) {
        return false;
    }
    switch (a.fn) {
        case AggFn::count_star: case AggFn::count: case AggFn::min: case AggFn::max: case AggFn::bool_and: case AggFn::bool_or: return true;
        case AggFn::sum: case AggFn::avg: {
            const TypeId t = a.arg->get_type().id;
            return is_integer(t) || is_float(t) || t == TypeId::numeric || t == TypeId::interval;
        }
        default: return false;
    }
}

}

Expected<std::vector<Branch>> Query::grouped(const RExpr& r)
{
    const std::vector<SExpr> keys = r->get_exprs();
    const std::vector<SAgg> aggs = aggregates_of(r);
    const std::vector<SqlType> types = r->get_types();
    for (const auto& k: keys) {
        LOGOS_TRY_VOID(check(k));
    }
    LOGOS_TRY(const auto in, branches(r->get_in()));

    // Columns of the input, and what is made of them for each group. Those of DISTINCT are over the groups of the keys and the value.
    struct Of {
        std::vector<SExpr> columns;
        std::vector<Total> totals;
        std::vector<size_t> which;               // of the aggregates
        bool distinct{};
    };
    std::vector<Of> all(1);
    const auto column = [&](Of& of, const SExpr& e) {
        const std::string text = e.doc()->text(e);
        for (size_t i = 0; i < of.columns.size(); i++) {
            if (of.columns[i]->get_type() == e->get_type() && of.columns[i]->get_type().coll == e->get_type().coll && e.doc()->text(of.columns[i]) == text) {
                return slot(int(i), e->get_type());
            }
        }
        of.columns.push_back(e);
        return slot(int(of.columns.size() - 1), e->get_type());
    };
    for (size_t i = 0; i < aggs.size(); i++) {
        SAgg a = aggs[i];
        for (const auto* es: {&a.order, &a.direct, &a.witnesses}) {
            for (const auto& e: *es) {
                LOGOS_TRY_VOID(check(e));
            }
        }
        for (const auto& e: {a.arg, a.arg2, a.filter, a.raw, a.raw2}) {
            LOGOS_TRY_VOID(check(e));
        }
        Total t{.kind = Total::aggregate, .is = {}, .type = a.type, .native = by_parts(a)};
        const bool counts = a.fn == AggFn::count || a.fn == AggFn::sum || a.fn == AggFn::avg;
        if (t.native && a.distinct && !counts) {
            a.distinct = false;                  // it changes nothing
        }
        if (t.native) {
            SExpr arg = a.arg;
            if (a.filter) {
                arg = when(a.filter, arg ? arg : truth(true));
                a.fn = a.fn == AggFn::count_star ? AggFn::count : a.fn;
            }
            Of* of = &all[0];
            if (a.distinct) {
                const std::string text = arg.doc()->text(arg);
                const auto same = std::ranges::find_if(all, [&](const Of& o) { return o.distinct && arg.doc()->text(o.columns[0]) == text; });
                of = same != all.end() ? &*same : &all.emplace_back();
                of->distinct = true;
            }
            t.is.fn = a.fn;
            t.is.type = a.type;
            if (arg) {
                t.is.arg = column(*of, arg);
            }
            of->totals.push_back(std::move(t));
            of->which.push_back(i);
            continue;
        }
        // The row engine has the aggregate as it is, over those of the input's columns that it reads.
        const auto read = [&](const SExpr& e) {
            if (!e) {
                return e;
            }
            if (has_sub(e)) {
                return column(all[0], e);
            }
            return rewritten(e, [&](const SExpr& x) {
                return x->get_kind() == BK::column || x->get_kind() == BK::outer ? std::optional(column(all[0], x)) : std::nullopt;
            });
        };
        for (auto* es: {&a.order, &a.direct}) {
            for (auto& e: *es) {
                e = read(e);
            }
        }
        for (auto* e: {&a.arg, &a.arg2, &a.filter, &a.raw, &a.raw2}) {
            *e = read(*e);
        }
        t.is = std::move(a);
        all[0].totals.push_back(std::move(t));
        all[0].which.push_back(i);
    }

    bool asks = std::ranges::any_of(in, [](const Branch& b) { return reads_outer(b); }) || std::ranges::any_of(keys, [](const SExpr& e) { return reads_outer(e); });
    for (const Of& of: all) {
        asks = asks || std::ranges::any_of(of.columns, [](const SExpr& e) { return reads_outer(e); });
    }
    Branch out;
    std::vector<SExpr> values(aggs.size());
    for (Of& of: all) {
        if (!of.distinct && of.totals.empty() && all.size() > 1) {
            continue;                            // the others say which groups there are
        }
        Part p{.kind = Part::groups, .types = {types.begin(), types.begin() + ptrdiff_t(keys.size())}, .asked = asks, .keys = keys.size()};
        std::vector<SExpr> outs = keys;
        outs.append_range(of.columns);
        for (const Branch& b: in) {
            LOGOS_TRY(auto bs, projected(b, outs));
            std::ranges::move(bs, std::back_inserter(p.branches));
        }
        if (of.distinct) {
            Part each{.kind = Part::groups, .branches = std::move(p.branches), .types = p.types, .asked = asks, .keys = keys.size() + 1};
            each.types.push_back(of.columns[0]->get_type());
            p.branches.clear();
            p.branches.push_back(of_part(close(std::move(each))));
        }
        if (keys.empty()) {
            p.always.emplace_back();
        }
        for (const Total& t: of.totals) {
            p.types.push_back(t.type);
        }
        p.totals = std::move(of.totals);
        Branch s = of_part(close(std::move(p)));
        const size_t first = out.from.size();
        beside(out, s, nullptr);
        if (first) {
            out.from.back().group_of = 0;
            out.from.back().given.clear();
        }
        else {
            out.outs.assign(s.outs.begin(), s.outs.begin() + ptrdiff_t(keys.size()));
        }
        for (size_t i = 0; i < of.which.size(); i++) {
            values[of.which[i]] = s.outs[keys.size() + i];
        }
    }
    out.outs.append_range(values);
    std::vector<Branch> r_;
    r_.push_back(std::move(out));
    return r_;
}

// ---- Joins

Expected<std::vector<Branch>> Query::joined(const RExpr& r)
{
    std::vector<SExpr> conds;
    std::vector<SExpr> preds = r->get_exprs();
    if (r->get_pred()) {
        preds.push_back(r->get_pred());
    }
    for (const auto& p: preds) {
        LOGOS_TRY_VOID(check_conditions(p));
        conjuncts_of<SExpr>(p, conds);
    }
    const std::vector<RExpr> inputs = r->get_inputs();
    if (const JoinKind kind = r->get_join(); kind != JoinKind::inner && kind != JoinKind::cross) {
        LOGOS_TRY(auto ls, branches(inputs[0]));
        LOGOS_TRY(auto l, one(std::move(ls), inputs[0]->get_types()));
        LOGOS_TRY(auto rs, branches(inputs[1]));
        return outer_joined(kind, std::move(l), std::move(rs), nullptr, conds, inputs[1]->get_types());
    }
    Branch all;
    for (const auto& in: inputs) {
        // What a LATERAL one takes is of those before it, and of their rows that are left by the conditions on them.
        std::vector<SExpr> values;
        const bool lateral = lateral_unit(in);
        if (lateral) {
            std::vector<SExpr> now;
            std::erase_if(conds, [&](const SExpr& c) {
                std::vector<int> slots;
                slots_of(*c, slots);
                const bool is = !has_sub(c) && std::ranges::all_of(slots, [&](int x) { return size_t(x) < all.outs.size(); });
                if (is) {
                    now.push_back(c);
                }
                return is;
            });
            LOGOS_TRY(auto bs, filtered(std::move(all), now));
            all = std::move(bs[0]);
            for (const auto& e: in->get_exprs()) {
                LOGOS_TRY_VOID(check(e));
                values.push_back(over(e, all.outs));
            }
        }
        Branch s;
        {
            std::optional<Inside> inside;
            if (lateral) {
                inside.emplace(*this, all, values);
            }
            LOGOS_TRY(auto bs, branches(lateral ? in->get_in2() : in));
            LOGOS_TRY(s, one(std::move(bs), in->get_types()));
        }
        beside(all, s, lateral ? &values : nullptr);
        all.outs.append_range(s.outs);
    }
    return filtered(std::move(all), conds);
}

// A LATERAL one beside a relation.
Expected<std::vector<Branch>> Query::lateral(const RExpr& r)
{
    std::vector<SExpr> conds;
    if (r->get_pred()) {
        LOGOS_TRY_VOID(check_conditions(r->get_pred()));
        conjuncts_of<SExpr>(r->get_pred(), conds);
    }
    for (const auto& e: r->get_exprs()) {
        LOGOS_TRY_VOID(check(e));
    }
    LOGOS_TRY(auto ls, branches(r->get_in()));
    LOGOS_TRY(auto l, one(std::move(ls), r->get_in()->get_types()));
    std::vector<SExpr> values;
    for (const auto& e: r->get_exprs()) {
        values.push_back(over(e, l.outs));
    }
    std::vector<Branch> rs;
    {
        const Inside inside(*this, l, values);
        LOGOS_TRY(rs, branches(r->get_in2()));
    }
    return outer_joined(r->get_join(), std::move(l), std::move(rs), &values, conds, r->get_in2()->get_types());
}

// `l` with each of `rs` where these hold, over the columns of both; and what of either has none, as the kind says.
Expected<std::vector<Branch>> Query::outer_joined(JoinKind kind, Branch l, std::vector<Branch> rs, const std::vector<SExpr>* values,
                                                  const std::vector<SExpr>& conds, const std::vector<SqlType>& right)
{
    const bool lefts = kind == JoinKind::left || kind == JoinKind::full, rights = kind == JoinKind::right || kind == JoinKind::full;
    if (rights) {
        LOGOS_TRY(auto r, one(std::move(rs), right));
        rs.clear();
        rs.push_back(std::move(r));
    }
    std::optional<Branch> alone;
    if (rights) {
        alone = rs[0];
    }
    std::vector<Branch> out;
    {
        const Kept kept(*this);
        for (Branch& s: rs) {
            Branch b = l;
            beside(b, s, values);
            b.outs.append_range(s.outs);
            LOGOS_TRY(auto bs, filtered(std::move(b), conds));
            std::ranges::move(bs, std::back_inserter(out));
        }
    }
    const size_t n = l.from.size();
    if (rights) {
        const size_t count = alone->from.size();
        alone->matches.push_back(match(matching(out, n, count), 0, count, true));
        std::vector<SExpr> outs;
        for (const auto& o: l.outs) {
            outs.push_back(null_of(o->get_type()));
        }
        alone->outs.insert(alone->outs.begin(), outs.begin(), outs.end());
    }
    if (lefts) {
        l.matches.push_back(match(matching(out, 0, n), 0, n, true));
        for (const SqlType& t: right) {
            l.outs.push_back(null_of(t));
        }
        out.push_back(std::move(l));
    }
    if (rights) {
        out.push_back(std::move(*alone));
    }
    return out;
}

}
