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

constexpr std::string_view BY_REFRESH = "Without incremental = true the view is filled by REFRESH MATERIALIZED VIEW.";

std::string_view text_of(Not n)
{
    switch (n) {
        case Not::grouping: return "cannot have aggregates, GROUP BY or HAVING yet";
        case Not::distinct: return "cannot have DISTINCT yet";
        case Not::set: return "cannot have UNION, INTERSECT or EXCEPT yet, but for UNION ALL";
        case Not::outer: return "cannot have LEFT, RIGHT or FULL JOIN yet";
        case Not::subquery: return "cannot have a subquery in an expression yet";
        case Not::lateral: return "cannot have LATERAL yet";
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
            found(Not::subquery, e.pos());
        }
        if (e.over()) {
            found(Not::window, e.pos());
        }
        else if (e.kind() == EK::func && returns_sets(e.op())) {
            found(Not::many, e.pos());
        }
        else if (e.kind() == EK::func && (e.star() || e.filter() || e.distinct() || sql_agg_of(e.op()))) {
            found(Not::grouping, e.pos());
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
        if (t.lateral()) {
            found(Not::lateral, t.pos());
        }
        switch (t.kind()) {
            case RangeKind::join:
                look(t.left());
                if (t.join() == JoinKind::left || t.join() == JoinKind::right || t.join() == JoinKind::full) {
                    found(Not::outer, t.pos() ? t.pos() : t.right().pos());
                }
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
        if (q.op() != SetOp::none && !(q.op() == SetOp::union_ && q.all())) {
            found(Not::set, q.pos() ? q.pos() : q.right().pos());
        }
        look(q.right());
        for (const ItemRef i: q.items()) {
            if (q.distinct()) {
                found(Not::distinct, i.pos() ? i.pos() : i.expr() ? i.expr().pos() : 0);
            }
            look(i.expr());
        }
        for (const RangeRef t: q.from()) {
            look(t);
        }
        look(q.where());
        for (const ExprRef e: q.group()) {
            found(Not::grouping, e ? e.pos() : 0);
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
        case Fn::branch_checkout: case Fn::active_branch: case Fn::branch_reset: case Fn::current_point: case Fn::backend_thread:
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

SExpr over(const SExpr& e, const std::vector<SExpr>& columns)
{
    if (!e) {
        return e;
    }
    if (e->get_kind() == BK::column) {
        return columns[size_t(e->get_index())];
    }
    auto c = clone(e);
    map_args(c, row_args(*c), [&](const SExpr& a) { return over(a, columns); });
    c->set_lhs(over(c->get_lhs(), columns));
    if (!c->get_items().empty()) {
        std::vector<SExpr> items = c->get_items();
        for (auto& a: items) {
            a = over(a, columns);
        }
        c->set_items(items);
    }
    c->set_else(over(c->get_else(), columns));
    set_key(*c);
    return c;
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
    is->part(std::move(bs), r->get_types());
    return is;
}

size_t Query::part(std::vector<Branch> of, std::vector<SqlType> types)
{
    Part p;
    p.branches = std::move(of);
    p.types = std::move(types);
    parts.push_back(std::move(p));
    return parts.size() - 1;
}

Branch Query::of_part(size_t p)
{
    Branch b;
    b.from.push_back({0, p, parts[p].types});
    for (size_t i = 0; i < parts[p].types.size(); i++) {
        b.outs.push_back(slot(int(i), parts[p].types[i]));
    }
    return b;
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
        case BK::exists: case BK::scalar_sub: case BK::in_sub: case BK::array_sub: case BK::outer: return refused(Not::subquery);
        case BK::srf: return refused(Not::many);
        case BK::window: return refused(Not::window);
        case BK::agg: return refused(Not::grouping);
        case BK::param: return sql_error("0A000", "materialized views may not be defined using bound parameters");
        case BK::call:
            if (e->get_fn() == Fn::user) {
                return here(std::format("an incremental materialized view cannot call a user function yet: {}()", e->get_ufn()->name), "");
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
    if (!immutable_expr(e) || (e->get_kind() == BK::call && !steady(e))) {
        return here("an incremental materialized view cannot have an expression whose value is not of its arguments alone",
                    "Its value may be another by the time, by the session's settings or by the catalog, while no table changes.");
    }
    if (e->get_kind() == BK::cast && e->get_args()[0]->get_type().id == TypeId::enum_ && e->get_type().id != TypeId::enum_) {
        return here("an incremental materialized view cannot have the text of an enum's value", "ALTER TYPE .. RENAME VALUE would change it, while no table changes.");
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
    if (nodes(e, sizes) > MOST_NODES) {
        std::vector<SqlType> types;
        for (const auto& o: b.outs) {
            types.push_back(o->get_type());
        }
        std::vector<Branch> of;
        of.push_back(std::move(b));
        b = of_part(part(std::move(of), std::move(types)));
    }
    return over(e, b.outs);
}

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
                out.push_back({{}, {}, row});
            }
            return out;
        case PK::scan: {
            const auto g = ref.get_if<l4ir::Get::Ref>();
            const Table& t = *r.doc()->env().tables.at(*g->table());
            Branch b;
            b.from.push_back({t.oid, 0, r->get_types()});
            for (size_t i = 0; i < r->get_types().size(); i++) {
                b.outs.push_back(slot(int(i), r->get_types()[i]));
            }
            out.push_back(std::move(b));
            return out;
        }
        case PK::external: return refused(Not::system);
        case PK::filter: {
            LOGOS_TRY_VOID(check(r->get_pred()));
            LOGOS_TRY(out, branches(r->get_in()));
            std::vector<SExpr> all;
            conjuncts_of<SExpr>(r->get_pred(), all);
            for (auto& b: out) {
                for (const auto& c: all) {
                    LOGOS_TRY(auto x, placed(c, b));
                    b.conds.push_back(std::move(x));
                }
            }
            return out;
        }
        case PK::project: {
            for (const auto& e: r->get_exprs()) {
                LOGOS_TRY_VOID(check(e));
            }
            LOGOS_TRY(out, branches(r->get_in()));
            for (auto& b: out) {
                std::vector<SExpr> outs;
                size_t parts_before = parts.size();
                for (size_t i = 0; i < r->get_exprs().size(); i++) {
                    LOGOS_TRY(auto x, placed(r->get_exprs()[i], b));
                    if (parts.size() != parts_before) {
                        // What is under them is a part now: from the first one again.
                        parts_before = parts.size();
                        outs.clear();
                        i = size_t(-1);
                        continue;
                    }
                    outs.push_back(std::move(x));
                }
                b.outs = std::move(outs);
            }
            return out;
        }
        case PK::join: return joined(r);
        case PK::setop: {
            const auto s = ref.get_if<l4ir::SetOp::Ref>();
            if (SetOp(s->op()) != SetOp::union_ || !s->all().value_or(0)) {
                return refused(Not::set);
            }
            LOGOS_TRY(out, branches(r->get_in()));
            LOGOS_TRY(auto more, branches(r->get_in2()));
            std::ranges::move(more, std::back_inserter(out));
            return out;
        }
        case PK::sort:
        case PK::limit: {
            const auto t = ref.get_if<l4ir::TopK::Ref>();
            if (t->limit() || t->offset()) {
                return refused(Not::limit);
            }
            return branches(r->get_in());                      // a table has no order
        }
        case PK::program: {
            Part p;
            p.is_program = true;
            const auto x = ref.get_if<l4ir::Program::Ref>();
            p.program = std::string(x->text());
            p.types = r->get_types();
            for (const auto& in: r->get_inputs()) {
                LOGOS_TRY(auto bs, branches(in));
                p.tables.push_back(part(std::move(bs), in->get_types()));
                parts.back().set = true;
            }
            parts.push_back(std::move(p));
            out.push_back(of_part(parts.size() - 1));
            return out;
        }
        case PK::aggregate: return refused(Not::grouping);
        case PK::distinct: return refused(Not::distinct);
        case PK::window: return refused(Not::window);
        case PK::project_set:
        case PK::range: return refused(Not::many);
        case PK::recursive:
        case PK::worktable: return refused(Not::recursive);
        case PK::lateral: return refused(Not::lateral);
        default: return sql_error("0A000", "an incremental materialized view cannot have this query yet");
    }
}

Expected<std::vector<Branch>> Query::joined(const RExpr& r)
{
    if (r->get_join() != JoinKind::inner && r->get_join() != JoinKind::cross) {
        return refused(Not::outer);
    }
    Branch all;
    size_t width = 0;
    for (const auto& in: r->get_inputs()) {
        LOGOS_TRY(auto bs, branches(in));
        Branch b = bs.size() == 1 ? std::move(bs[0]) : of_part(part(std::move(bs), in->get_types()));
        size_t own = 0;
        for (const auto& s: b.from) {
            own += s.types.size();
        }
        std::vector<int> map(own);
        for (size_t i = 0; i < own; i++) {
            map[i] = int(width + i);
        }
        for (auto& s: b.from) {
            all.from.push_back(std::move(s));
        }
        for (const auto& c: b.conds) {
            all.conds.push_back(width ? remap(c, map) : c);
        }
        for (const auto& o: b.outs) {
            all.outs.push_back(width ? remap(o, map) : o);
        }
        width += own;
    }
    std::vector<SExpr> preds = r->get_exprs();
    if (r->get_pred()) {
        preds.push_back(r->get_pred());
    }
    std::vector<SExpr> conds;
    for (const auto& p: preds) {
        LOGOS_TRY_VOID(check(p));
        conjuncts_of<SExpr>(p, conds);
    }
    for (const auto& c: conds) {
        LOGOS_TRY(auto x, placed(c, all));
        all.conds.push_back(std::move(x));
    }
    std::vector<Branch> out;
    out.push_back(std::move(all));
    return out;
}

}
