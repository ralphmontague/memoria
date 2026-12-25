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

// The binder (docs/sql-architecture-design.md, M1): queries.

#include "internal.hpp"
#include "../ir/l2_write.hpp"

namespace memoria::sql {

namespace binder_impl {

// Grouped: group expressions to their slots, aggregates after them.
Expected<BExprP> regroup(const BExprP& e, const std::vector<BExprP>& groups, int ngroups, int gid)
{
    if (!e) return e;
    if (e->get_kind() == BK::call && e->get_fn() == Fn::grouping) {
        // GROUPING(a, ...): a bit per argument, set when the row's grouping set
        // lacks it (PostgreSQL's); 0 for a plain GROUP BY.
        auto r = mk(BK::call, SqlType{TypeId::int4});
        r->set_fn(Fn::grouping_bits);
        std::vector<BExprP> bits{gid >= 0 ? colref(gid, SqlType{TypeId::int8}) : constant(Value::of_int(TypeId::int8, 0), SqlType{TypeId::int8})};
        for (size_t i = 0; i < e->get_args().size(); i++) {
            const auto& a = e->get_args()[i];
            int found = -1;
            for (size_t g = 0; g < groups.size() && found < 0; g++) {
                if (groups[g]->get_key() == a->get_key()) found = int(g);
            }
            if (found < 0) {
                return sql_error_at("42803", "arguments to GROUPING must be grouping expressions of the associated query level",
                                    i < e->get_items().size() ? uint32_t(e->get_items()[i]->get_val().i) : 0);
            }
            bits.push_back(constant(Value::of_int(TypeId::int4, found), SqlType{TypeId::int4}));
        }
        r->set_args(std::move(bits));
        set_key(*r);
        return r;
    }
    for (size_t g = 0; g < groups.size(); g++) {
        if (groups[g]->get_key() == e->get_key()) {
            return colref(int(g), e->get_type());
        }
    }
    if (e->get_kind() == BK::agg) {
        return colref(ngroups + e->get_index(), e->get_type());
    }
    if (e->get_kind() == BK::column) {
        return sql_error("42803", std::format("column \"{}\" must appear in the GROUP BY clause or be used in an aggregate function",
                                              e->get_name()));
    }
    auto c = clone(e);
    for (size_t i = 0; i < row_args(*c); i++) {
        LOGOS_TRY(auto x, regroup(c->get_args()[i], groups, ngroups, gid));
        c->set_arg(i, std::move(x));
    }
    LOGOS_TRY(auto lhs, regroup(c->get_lhs(), groups, ngroups, gid));
    c->set_lhs(std::move(lhs));
    if (!c->get_items().empty()) {
        std::vector<BExprP> items = c->get_items();
        for (auto& a: items) {
            LOGOS_TRY(a, regroup(a, groups, ngroups, gid));
        }
        c->set_items(std::move(items));
    }
    LOGOS_TRY(auto otherwise, regroup(c->get_else(), groups, ngroups, gid));
    c->set_else(std::move(otherwise));
    set_key(*c);
    return c;
}

// A set-returning function's call replaced by its column of the project_set node.
BExprP resrf(const BExprP& e, int base)
{
    if (!e) return e;
    if (e->get_kind() == BK::srf) {
        return colref(base + e->get_index(), e->get_type(), e->get_name());
    }
    auto c = clone(e);
    auto each = [&](const std::vector<BExprP>& xs) {
        std::vector<BExprP> r;
        r.reserve(xs.size());
        for (const auto& x: xs) r.push_back(resrf(x, base));
        return r;
    };
    c->set_args(each(c->get_args()));
    c->set_lhs(resrf(c->get_lhs(), base));
    c->set_items(each(c->get_items()));
    c->set_else(resrf(c->get_else(), base));
    set_key(*c);
    return c;
}

bool has_srf(const BExprP& e)
{
    if (!e) return false;
    if (e->get_kind() == BK::srf) return true;
    for (const auto& a: e->get_args()) {
        if (has_srf(a)) return true;
    }
    for (const auto& a: e->get_items()) {
        if (has_srf(a)) return true;
    }
    return has_srf(e->get_lhs()) || has_srf(e->get_else());
}

// PostgreSQL's places a set-returning function may not be in: a CASE's or
// COALESCE's branches (evaluated lazily), an aggregate's or a window function's
// arguments; and, here, another one's arguments (PostgreSQL runs those as
// ProjectSet nodes one over another).
Expected<void> srf_in_lazy(const BExprP& e)
{
    if (!e) return {};
    if (e->get_kind() == BK::case_ && has_srf(e)) {
        return sql_error("0A000", "set-returning functions are not allowed in CASE");
    }
    if (e->get_kind() == BK::call && e->get_fn() == Fn::coalesce && has_srf(e)) {
        return sql_error("0A000", "set-returning functions are not allowed in COALESCE");
    }
    for (const auto& a: e->get_args()) {
        LOGOS_TRY_VOID(srf_in_lazy(a));
    }
    for (const auto& a: e->get_items()) {
        LOGOS_TRY_VOID(srf_in_lazy(a));
    }
    LOGOS_TRY_VOID(srf_in_lazy(e->get_lhs()));
    return srf_in_lazy(e->get_else());
}

Expected<void> check_srfs(const std::vector<BExprP>& items, const std::vector<AggSpec>& aggs, const std::vector<WinSpec>& wins,
                          const std::vector<SrfCall>& srfs)
{
    if (srfs.empty()) return {};
    for (const auto& it: items) {
        LOGOS_TRY_VOID(srf_in_lazy(it));
    }
    for (const auto& a: aggs) {
        bool in = has_srf(a.arg) || has_srf(a.arg2) || has_srf(a.filter);
        for (const auto& o: a.order) in |= has_srf(o);
        if (in) return sql_error("42803", "aggregate function calls cannot contain set-returning function calls");
    }
    for (const auto& w: wins) {
        bool in = has_srf(w.agg.arg);
        for (const auto* v: {&w.args, &w.partition, &w.order}) {
            for (const auto& x: *v) in |= has_srf(x);
        }
        if (in) return sql_error("42803", "window function calls cannot contain set-returning function calls");
    }
    for (const auto& c: srfs) {
        for (const auto& a: c.args) {
            if (has_srf(a)) {
                return sql_error("0A000", "a set-returning function in another's arguments is not supported");
            }
        }
    }
    return {};
}

// A window function's call replaced by its column of the window node.
BExprP rewin(const BExprP& e, int base)
{
    if (!e) return e;
    if (e->get_kind() == BK::window) {
        return colref(base + e->get_index(), e->get_type(), e->get_name());
    }
    auto c = clone(e);
    auto each = [&](const std::vector<BExprP>& xs) {
        std::vector<BExprP> r;
        r.reserve(xs.size());
        for (const auto& x: xs) r.push_back(rewin(x, base));
        return r;
    };
    c->set_args(each(c->get_args()));
    c->set_lhs(rewin(c->get_lhs(), base));
    c->set_items(each(c->get_items()));
    c->set_else(rewin(c->get_else(), base));
    set_key(*c);
    return c;
}

PlanP project(PlanP in, std::vector<BExprP> exprs, std::vector<std::string> names)
{
    auto p = std::make_shared<Plan>();
    p->kind = PK::project;
    p->in = std::move(in);
    for (const auto& e: exprs) p->types.push_back(e->get_type());
    p->exprs = std::move(exprs);
    p->names = std::move(names);
    return p;
}

bool is_int_literal(ExprRef e)
{
    return e.kind() == EK::literal && e.lit() == Lit::integer;
}

// PostgreSQL's findTargetlistEntrySQL92: a constant there is a position or 42601.
Expected<void> no_other_constant(ExprRef e, std::string_view clause)
{
    if (e.kind() == EK::literal && e.lit() != Lit::integer) {
        auto err = sql_error("42601", std::format("non-integer constant in {}", clause));
        if (e.pos()) return Unexpected(with_position(std::move(err.error()), uint32_t(e.pos())));
        return err;
    }
    return {};
}
}   // namespace binder_impl

Expected<PlanP> Binder::select(QueryRef q, Scope* parent, std::vector<BExprP>* corr)
{
    struct Level {
        Binder& b;
        size_t mark;
        ~Level()
        {
            b.seen_.resize(mark);
            b.depth_--;
        }
    } level{*this, seen_.size()};
    depth_++;
    Scope s;
    s.parent = parent;
    s.corr = corr;
    s.query = q.id();
    LOGOS_TRY(auto plan, from_clause(q, s));

    // The select list: '*' expanded.
    std::vector<AggSpec> aggs;
    s.aggs = &aggs;
    s.no_aggs = "WHERE";
    bool grouping_used = false;
    s.has_grouping = &grouping_used;
    std::vector<WinSpec> wins;
    s.wins = &wins;
    // G8: the WINDOW clause checked whole (PostgreSQL's: its entries used or not).
    const Windows named = q.windows();
    s.named_windows = named;
    std::vector<uint8_t> windows_used(named.size(), 0);
    s.windows_used = &windows_used;
    for (size_t i = 0; i < named.size(); i++) {
        for (size_t k = 0; k < i; k++) {
            if (named[k].name() == named[i].name()) {
                return sql_error_at("42P20", std::format("window \"{}\" is already defined", named[i].name()), named[i].pos());
            }
        }
        LOGOS_TRY_VOID(resolved_window(named[i], named, i, true));
    }
    std::vector<SrfCall> srfs;
    s.srfs = &srfs;
    std::vector<BExprP> items;
    std::vector<std::string> names;
    std::vector<ExprRef> item_ast;
    for (const auto& it: q.items()) {
        if (it.star()) {
            bool any = false;
            // '*': the FROM's columns, USING's first and once; t.*: t's own,
            // in its order, a USING column too (PostgreSQL's).
            std::vector<std::pair<int, int>> own;
            if (!it.star_qual().empty()) {
                for (size_t r = 0; r < s.rels.size(); r++) {
                    if (!qual_matches(s.rels[r], it.star_qual())) continue;
                    for (size_t c = 0; c < s.rels[r].cols.size(); c++) own.emplace_back(int(r), int(c));
                }
            }
            const bool text = view_text && view_text->stars && !view_depth_ && it.pos();
            std::string expanded;
            for (auto [r, c]: it.star_qual().empty() ? s.star : own) {
                const auto& rel = s.rels[size_t(r)];
                if (text) {
                    // A USING column (merged: its right copy hidden) unqualified.
                    const auto& n = rel.cols[size_t(c)];
                    const bool merged = it.star_qual().empty() && std::ranges::any_of(s.rels, [&](const Rel& x) {
                        for (size_t k = 0; k < x.cols.size(); k++) {
                            if (x.hidden[k] && x.cols[k] == n) return true;
                        }
                        return false;
                    });
                    expanded += expanded.empty() ? "" : ", ";
                    expanded += merged || rel.alias.empty() ? sql_ident(n) : sql_ident(rel.alias) + "." + sql_ident(n);
                }
                rel.mark(size_t(c));
                items.push_back(colref(rel.offset + c, rel.types[size_t(c)], rel.alias + "." + rel.cols[size_t(c)]));
                names.push_back(rel.cols[size_t(c)]);
                item_ast.push_back(ExprRef());
                if (resolutions) [[unlikely]] resolutions->stars[it.id()].push_back(Resolution{.kind = Resolution::K::column, .col = c, .level = q.id(), .range = rel.ref});   // M3 Q1
                any = true;
            }
            if (resolutions) [[unlikely]] resolutions->stars.try_emplace(it.id());   // (none: no columns)
            if (!it.star_qual().empty() && !any) {
                bool known = false;
                for (const auto& rel: s.rels) known |= qual_matches(rel, it.star_qual());
                if (!known) {
                    return it.pos() && !view_depth_ ? Unexpected(with_position(std::move(missing_rte(it.star_qual(), s).error()), uint32_t(it.pos())))
                                                  : missing_rte(it.star_qual(), s);
                }
            }
            if (it.star_qual().empty() && s.rels.empty()) {
                return sql_error("42601", "SELECT * with no tables specified is not valid");
            }
            if (text) view_text->star_text[uint32_t(it.pos())] = std::move(expanded);
            continue;
        }
        if (it.expr().kind() == EK::field && it.expr().star()) {
            // (x).*: x's fields, each a column (PostgreSQL's expansion).
            LOGOS_TRY(auto x, expr(it.expr().args()[0], s));
            if (x->get_type().id != TypeId::record || x->get_type().mod < 0) {
                return sql_error("42809", std::format("type {} is not composite", tname(x->get_type())));
            }
            const auto fields = record_shape_fields(x->get_type().mod);
            for (size_t i = 0; i < fields.size(); i++) {
                items.push_back(call(Fn::record_field, fields[i].type, {x, constant(Value::of_int(TypeId::int4, int64_t(i)), SqlType{TypeId::int4})}));
                names.push_back(fields[i].name);
                item_ast.push_back(ExprRef());
                if (resolutions) [[unlikely]] resolutions->stars[it.id()].push_back(Resolution{.kind = Resolution::K::output, .col = int(i)});   // M3 Q2
            }
            continue;
        }
        if (view_text && !view_depth_ && it.alias().empty() && it.expr().kind() == EK::column && it.expr().pos()) {
            view_text->named_items.insert(uint32_t(it.expr().pos()));   // H-R2: its name the column's
        }
        LOGOS_TRY(auto e, expr(it.expr(), s));
        if (e->get_kind() == BK::call && e->get_fn() == Fn::array_ctor && e->get_type().id == TypeId::array && e->get_type().elem == TypeId::unknown && e->get_args().empty()) {
            // ARRAY[] output without a cast (transformArrayExpr's).
            return Unexpected(with_position(std::move(sql_error_detail_hint("42P18", "cannot determine type of empty array", "",
                                                                            "Explicitly cast to the desired type, for example ARRAY[]::integer[].")
                                                          .error()),
                                            it.expr().pos()));
        }
        names.push_back(it.alias().empty() ? col_name(*e, it.expr()) : it.alias());
        items.push_back(e);
        item_ast.push_back(it.expr());
    }
    s.srfs = nullptr;
    LOGOS_TRY_VOID(check_srfs(items, aggs, wins, srfs));
    // The columns' sources: a column of the FROM's relations as it is.
    std::vector<ColumnOrigin> origins(items.size());
    bool any_origin = false;
    for (size_t i = 0; i < items.size(); i++) {
        if (items[i]->get_kind() != BK::column) continue;
        for (const auto& rel: s.rels) {
            const int c = items[i]->get_index() - rel.offset;
            if (c >= 0 && size_t(c) < rel.cols.size()) {
                if (size_t(c) < rel.origins.size()) {
                    origins[i] = rel.origins[size_t(c)];
                    any_origin = any_origin || origins[i].table_oid != 0;
                }
                break;
            }
        }
    }

    // GROUP BY: an output column's number or name, or an expression of the input.
    std::vector<BExprP> groups;
    for (const auto& g: q.group()) {
        LOGOS_TRY_VOID(no_other_constant(g, "GROUP BY"));
        if (is_int_literal(g)) {
            const long n = std::strtol(std::string(g.text()).c_str(), nullptr, 10);
            if (n < 1 || size_t(n) > items.size()) {
                return sql_error("42P10", std::format("GROUP BY position {} is not in select list", n));
            }
            if (contains_agg(*items[size_t(n - 1)])) {
                return sql_error("42803", "aggregate functions are not allowed in GROUP BY");
            }
            groups.push_back(items[size_t(n - 1)]);
            continue;
        }
        auto saved = s.aggs;
        s.aggs = nullptr;
        s.wins = nullptr;
        s.no_aggs = "GROUP BY";
        auto e = expr(g, s);
        s.aggs = saved;
        s.wins = &wins;
        if (!e && g.kind() == EK::column && g.qual().empty()) {
            // An output column's name.
            bool found = false;
            for (size_t i = 0; i < names.size(); i++) {
                if (names[i] == g.text() && item_ast[i]) {
                    groups.push_back(items[i]);
                    resolved(g.id(), Resolution{.kind = Resolution::K::output, .col = int(i), .level = q.id()});   // M3 Q1
                    found = true;
                    break;
                }
            }
            if (found) continue;
        }
        LOGOS_TRY(auto ge, std::move(e));
        groups.push_back(ge);
    }
    // F67: a table's columns depend on its primary key. With all of the key's
    // columns in a plain GROUP BY, the table's other columns are grouped by too
    // (the groups are the same), so the select list and HAVING may read them,
    // as PostgreSQL's check_functional_grouping allows.
    if (!groups.empty() && !q.has_grouping_sets()) {
        auto grouped_by = [&](int slot) {
            return std::ranges::any_of(groups, [&](const BExprP& g) { return g->get_kind() == BK::column && g->get_index() == slot; });
        };
        for (const auto& rel: s.rels) {
            if (rel.pk.empty()) continue;
            if (!std::ranges::all_of(rel.pk, [&](int c) { return grouped_by(rel.offset + c); })) continue;
            for (size_t c = 0; c < rel.cols.size(); c++) {
                const int slot = rel.offset + int(c);
                if (grouped_by(slot)) continue;
                // A column of a type without equality (json) stays out: read, it is the error it was.
                if (needs_equality(rel.types[c])) {
                    if (rel.used && c < rel.used->size()) (*rel.used)[c] = 1;
                    groups.push_back(colref(slot, rel.types[c], rel.cols[c]));
                }
            }
        }
    }

    BExprP having;
    if (q.having()) {
        s.wins = nullptr;
        s.no_aggs = "HAVING";
        LOGOS_TRY(having, expr(q.having(), s));
        LOGOS_TRY(having, boolean(having, "HAVING"));
        s.wins = &wins;
        s.no_aggs = "WHERE";
    }

    // ORDER BY: an output column (number, name, or the same expression), or
    // an expression of the input carried as a hidden column.
    struct Key {
        int col{-1};
        BExprP e;
        bool desc{};
        bool nulls_first{};
    };
    std::vector<Key> keys;
    for (const auto& o: q.order()) {
        Key k;
        k.desc = o.desc();
        k.nulls_first = o.nulls() == 0 ? o.desc() : o.nulls() == 1;
        LOGOS_TRY_VOID(no_other_constant(o.expr(), "ORDER BY"));
        if (is_int_literal(o.expr())) {
            const long n = std::strtol(std::string(o.expr().text()).c_str(), nullptr, 10);
            if (n < 1 || size_t(n) > items.size()) {
                return sql_error("42P10", std::format("ORDER BY position {} is not in select list", n));
            }
            k.col = int(n - 1);
        }
        else if (o.expr().kind() == EK::column && o.expr().qual().empty()) {
            int found = -1, count = 0;
            for (size_t i = 0; i < names.size(); i++) {
                if (names[i] == o.expr().text()) {
                    if (found < 0) found = int(i);
                    else if (items[i]->get_key() != items[size_t(found)]->get_key()) count++;
                }
            }
            if (count > 0) {
                return Unexpected(with_position(std::move(sql_error("42702", std::format("ORDER BY \"{}\" is ambiguous", o.expr().text())).error()),
                                                o.expr().pos()));
            }
            k.col = found;
            if (found >= 0) resolved(o.expr().id(), Resolution{.kind = Resolution::K::output, .col = found, .level = q.id()});   // M3 Q1
        }
        if (k.col < 0) {
            LOGOS_TRY(k.e, expr(o.expr(), s));
            if (is_unknown(k.e)) {
                LOGOS_TRY(k.e, coerce(k.e, SqlType{TypeId::text}));
            }
        }
        LOGOS_TRY_VOID(key_collation_ok(k.e ? *k.e : *items[size_t(k.col)], o.expr().pos()));
        keys.push_back(std::move(k));
    }

    // DISTINCT ON's expressions.
    std::vector<BExprP> don;
    for (const auto& d: q.distinct_on()) {
        LOGOS_TRY_VOID(no_other_constant(d, "DISTINCT ON"));
        if (is_int_literal(d)) {
            const long n = std::strtol(std::string(d.text()).c_str(), nullptr, 10);
            if (n < 1 || size_t(n) > items.size()) {
                return sql_error("42P10", std::format("SELECT DISTINCT ON position {} is not in select list", n));
            }
            don.push_back(items[size_t(n - 1)]);
            continue;
        }
        LOGOS_TRY(auto e, expr(d, s));
        don.push_back(e);
    }

    // A named window no OVER reads: its expressions bound all the same (PostgreSQL's
    // transformWindowDefinitions: an unknown column in it is an error; M3 Q1: a stored
    // query's every name resolved), then dropped.
    for (size_t i = 0; i < named.size(); i++) {
        if (windows_used[i]) continue;
        const WindowRef w = named[i];
        s.in_win_def = true;
        for (ExprRef p: w.partition()) {
            LOGOS_TRY_VOID(expr(p, s));
        }
        for (const SortRef o: w.order()) {
            LOGOS_TRY_VOID(expr(o.expr(), s));
        }
        s.in_win_def = false;
    }

    // Grouping.
    const bool sets = q.has_grouping_sets();
    // Grouping sets: the same expression twice is one group (PostgreSQL's
    // transformGroupClause), so GROUPING SETS ((a, b), (a)) and ROLLUP (a, b) lay out
    // their rows alike (M3 Q2b: a query's text reads back as its tree). `group_of`: a
    // GROUP BY expression's group.
    std::vector<int> group_of(groups.size());
    if (sets) {
        std::vector<BExprP> once;
        for (size_t g = 0; g < groups.size(); g++) {
            group_of[g] = -1;
            for (size_t h = 0; h < once.size() && group_of[g] < 0; h++) {
                if (once[h]->get_key() == groups[g]->get_key()) group_of[g] = int(h);
            }
            if (group_of[g] < 0) {
                group_of[g] = int(once.size());
                once.push_back(groups[g]);
            }
        }
        groups = std::move(once);
    }
    bool grouped = !groups.empty() || !aggs.empty() || sets;
    if (grouped) {
        for (const auto& g: groups) {
            LOGOS_TRY_VOID(needs_equality(g->get_type()));
        }
        const int ng = int(groups.size());
        auto aggregate = [&](const std::vector<BExprP>& keys_) {
            auto a = std::make_shared<Plan>();
            a->kind = PK::aggregate;
            a->in = plan;
            a->exprs = keys_;
            a->aggs = aggs;
            for (const auto& g: keys_) {
                a->types.push_back(g->get_type());
                a->names.push_back("?group?");
            }
            for (const auto& ag: aggs) {
                a->types.push_back(ag.type);
                a->names.push_back("?agg?");
            }
            // count(*) of a whole table: its row count (Plan::count_rows).
            a->count_rows = keys_.empty() && !aggs.empty() && plan->kind == PK::scan && plan->table && !plan->index && !plan->gin && !plan->part
                            && std::ranges::all_of(aggs, [](const AggSpec& s) { return s.fn == AggFn::count_star && !s.filter; });
            return a;
        };
        int gid = -1;
        if (!sets) {
            plan = aggregate(groups);
        }
        else {
            // ROLLUP, CUBE, GROUPING SETS (V6): an aggregate per set, its rows laid out
            // as [the groups (a set's absent ones NULL), the set's gid, the aggregates],
            // all of them appended. gid has the bit g of each group g the set lacks.
            const auto gsets = q.grouping_sets();
            if (gsets.size() > 4096) return sql_error("54001", "too many grouping sets present (maximum 4096)");
            if (ng > 62) return sql_error("54000", "too many grouping columns in grouping sets");
            PlanP all;
            for (const auto& set: gsets) {
                std::vector<bool> in(groups.size());
                for (int g: set) in[size_t(group_of[size_t(g)])] = true;
                std::vector<BExprP> ks;
                std::vector<int> at(groups.size(), -1);
                int64_t bits = 0;
                for (size_t g = 0; g < groups.size(); g++) {
                    if (in[g]) {
                        at[g] = int(ks.size());
                        ks.push_back(groups[g]);
                    }
                    else {
                        bits |= int64_t(1) << g;
                    }
                }
                auto a = aggregate(ks);
                std::vector<BExprP> cols;
                std::vector<std::string> names;
                for (size_t g = 0; g < groups.size(); g++) {
                    const int src = at[g];
                    cols.push_back(src >= 0 ? colref(src, groups[g]->get_type()) : constant(Value::null_of(groups[g]->get_type().id), groups[g]->get_type()));
                    names.push_back("?group?");
                }
                cols.push_back(constant(Value::of_int(TypeId::int8, bits), SqlType{TypeId::int8}));
                names.push_back("?gid?");
                for (size_t i = 0; i < aggs.size(); i++) {
                    cols.push_back(colref(int(ks.size() + i), aggs[i].type));
                    names.push_back("?agg?");
                }
                auto pr = project(a, cols, names);
                if (!all) {
                    all = pr;
                    continue;
                }
                auto u = std::make_shared<Plan>();
                u->kind = PK::setop;
                u->setop = SetOp::union_;
                u->all = true;
                u->in = all;
                u->in2 = pr;
                u->types = all->types;
                u->names = all->names;
                all = u;
            }
            plan = all;
            gid = ng;
        }
        const int na = sets ? ng + 1 : ng;   // the aggregates' first slot
        // 42803 at the column's reference, as PostgreSQL's: the column of the
        // message ("rel.col") found in the item's text.
        auto placed = [&](Error&& err, ExprRef ast_) -> Error {
            const std::string text = to_string(err);
            if (!ast_ || sqlstate(err) != "42803") return std::move(err);
            const size_t q1 = text.find('"'), q2 = q1 == std::string::npos ? q1 : text.find('"', q1 + 1);
            if (q2 == std::string::npos) return std::move(err);
            const std::string name = text.substr(q1 + 1, q2 - q1 - 1);
            const size_t dot = name.rfind('.');
            const std::string col = dot == std::string::npos ? name : name.substr(dot + 1);
            std::function<ExprRef(ExprRef)> find = [&](ExprRef x) -> ExprRef {
                if (x.kind() == EK::column && x.text() == col) return x;
                for (const auto& a: x.args()) {
                    if (a) {
                        if (auto r = find(a)) return r;
                    }
                }
                if (x.else_()) return find(x.else_());
                return {};
            };
            if (auto at = find(ast_)) return with_position(std::move(err), uint32_t(at.pos()));
            return std::move(err);
        };
        for (size_t i = 0; i < items.size(); i++) {
            auto r = regroup(items[i], groups, na, gid);
            if (!r) return Unexpected(placed(std::move(r.error()), i < item_ast.size() ? item_ast[i] : ExprRef()));
            items[i] = std::move(*r);
        }
        if (having) {
            auto r = regroup(having, groups, na, gid);
            if (!r) return Unexpected(placed(std::move(r.error()), q.having()));
            having = std::move(*r);
        }
        for (auto& k: keys) {
            if (k.e) {
                LOGOS_TRY(k.e, regroup(k.e, groups, na, gid));
            }
        }
        for (auto& d: don) {
            LOGOS_TRY(d, regroup(d, groups, na, gid));
        }
        for (auto& w: wins) {
            for (auto* v: {&w.args, &w.partition, &w.order}) {
                for (auto& x: *v) {
                    LOGOS_TRY(x, regroup(x, groups, na, gid));
                }
            }
            LOGOS_TRY(w.agg.arg, regroup(w.agg.arg, groups, na, gid));
        }
        for (auto& c: srfs) {
            for (auto& x: c.args) {
                LOGOS_TRY(x, regroup(x, groups, na, gid));
            }
        }
        if (having) {
            plan = filter(plan, having);
        }
    }
    else if (grouping_used) {
        return sql_error_at("42803", "arguments to GROUPING must be grouping expressions of the associated query level",
                            s.grouping_pos.value_or(0));
    }
    else if (having) {
        // HAVING without grouping: one group of all rows.
        return sql_error("0A000", "HAVING without GROUP BY or aggregates is not supported");
    }

    // Window functions: a column each after the input's (6.5).
    if (!wins.empty()) {
        const int base = int(plan->types.size());
        auto wp = std::make_shared<Plan>();
        wp->kind = PK::window;
        wp->in = plan;
        wp->types = plan->types;
        wp->names = plan->names;
        for (const auto& w: wins) {
            wp->types.push_back(w.type);
            wp->names.push_back("?window?");
        }
        wp->wins = std::move(wins);
        plan = wp;
        for (auto& it: items) it = rewin(it, base);
        for (auto& k: keys) {
            if (k.e) k.e = rewin(k.e, base);
        }
        for (auto& d: don) d = rewin(d, base);
        for (auto& c: srfs) {
            for (auto& x: c.args) x = rewin(x, base);
        }
    }

    // Set-returning functions: a column each after the input's, their rows side
    // by side (P3); ORDER BY, DISTINCT and LIMIT apply to the rows they make.
    if (!srfs.empty()) {
        const int base = int(plan->types.size());
        auto ps = std::make_shared<Plan>();
        ps->kind = PK::project_set;
        ps->in = plan;
        ps->types = plan->types;
        ps->names = plan->names;
        for (const auto& c: srfs) {
            ps->types.push_back(c.type);
            ps->names.push_back("?srf?");
        }
        ps->srfs = std::move(srfs);
        plan = ps;
        for (auto& it: items) it = resrf(it, base);
    }

    // An output column per ORDER BY expression that is not one.
    const size_t visible = items.size();
    std::vector<BExprP> all = items;
    std::vector<std::string> all_names = names;
    for (auto& k: keys) {
        if (k.col >= 0) continue;
        for (size_t i = 0; i < visible; i++) {
            if (items[i]->get_key() == k.e->get_key()) {
                k.col = int(i);
                break;
            }
        }
        if (k.col >= 0) continue;
        if (q.distinct() && q.distinct_on().empty()) {
            return sql_error("42P10", "for SELECT DISTINCT, ORDER BY expressions must appear in select list");
        }
        k.col = int(all.size());
        all.push_back(k.e);
        all_names.push_back("?order?");
    }
    std::vector<int> don_cols;
    for (auto& d: don) {
        int col = -1;
        for (size_t i = 0; i < all.size(); i++) {
            if (all[i]->get_key() == d->get_key()) {
                col = int(i);
                break;
            }
        }
        if (col < 0) {
            col = int(all.size());
            all.push_back(d);
            all_names.push_back("?distinct?");
        }
        don_cols.push_back(col);
    }
    if (!don.empty()) {
        // PostgreSQL: the leading ORDER BY expressions are DISTINCT ON's.
        for (size_t i = 0; i < keys.size() && i < don_cols.size(); i++) {
            bool in = std::find(don_cols.begin(), don_cols.end(), keys[i].col) != don_cols.end();
            if (!in) {
                return sql_error("42P10", "SELECT DISTINCT ON expressions must match initial ORDER BY expressions");
            }
        }
    }

    plan = project(plan, all, all_names);

    auto sort_node = [&](PlanP in) {
        auto p = std::make_shared<Plan>();
        p->kind = PK::sort;
        p->in = in;
        p->types = in->types;
        p->names = in->names;
        for (const auto& k: keys) {
            p->exprs.push_back(colref(k.col, in->types[size_t(k.col)]));
            p->desc.push_back(k.desc);
            p->nulls_first.push_back(k.nulls_first);
        }
        return p;
    };

    for (const auto& k: keys) {
        LOGOS_TRY_VOID(needs_order(plan->types[size_t(k.col)]));
    }
    if (q.distinct() && don.empty()) {
        for (const auto& t: plan->types) {
            LOGOS_TRY_VOID(needs_equality(t));
        }
        auto d = std::make_shared<Plan>();
        d->kind = PK::distinct;
        d->in = plan;
        d->types = plan->types;
        d->names = plan->names;
        plan = d;
        if (!keys.empty()) plan = sort_node(plan);
    }
    else if (!don.empty()) {
        if (!keys.empty()) plan = sort_node(plan);
        auto d = std::make_shared<Plan>();
        d->kind = PK::distinct;
        d->in = plan;
        d->types = plan->types;
        d->names = plan->names;
        for (int c: don_cols) {
            LOGOS_TRY_VOID(needs_equality(plan->types[size_t(c)]));
            d->exprs.push_back(colref(c, plan->types[size_t(c)]));
        }
        plan = d;
    }
    else if (!keys.empty()) {
        plan = sort_node(plan);
    }

    if (q.limit() || q.offset()) {
        auto l = std::make_shared<Plan>();
        l->kind = PK::limit;
        l->in = plan;
        l->types = plan->types;
        l->names = plan->names;
        if (q.with_ties()) {
            if (keys.empty()) return sql_error("42601", "WITH TIES cannot be specified without ORDER BY clause");
            l->with_ties = true;
            for (const auto& k: keys) l->exprs.push_back(colref(k.col, plan->types[size_t(k.col)]));
        }
        Scope none;
        if (q.limit()) {
            LOGOS_TRY(l->limit, expr(q.limit(), none));
            LOGOS_TRY(l->limit, coerce(l->limit, SqlType{TypeId::int8}));
        }
        if (q.offset()) {
            LOGOS_TRY(l->offset, expr(q.offset(), none));
            LOGOS_TRY(l->offset, coerce(l->offset, SqlType{TypeId::int8}));
        }
        plan = l;
    }

    if (all.size() != visible) {
        std::vector<BExprP> cols;
        for (size_t i = 0; i < visible; i++) cols.push_back(colref(int(i), plan->types[i]));
        plan = project(plan, cols, names);
    }
    if (any_origin) plan->origins = std::move(origins);
    return plan;
}

// G15: whether a query's column has an explicit collation (a COLLATE in its
// select list, PostgreSQL's target entry's derivation).
bool coll_explicit_of(const Plan* p, size_t i)
{
    for (int depth = 0; p && depth < 64; depth++) {
        if (!p->coll_explicit.empty()) return i < p->coll_explicit.size() && p->coll_explicit[i];
        if (p->kind == PK::setop) return false;
        if (p->kind == PK::project) {
            if (i >= p->exprs.size()) return false;
            const auto& e = *p->exprs[i];
            if (e.get_coll_how() == CollExplicit) return true;
            if (e.get_kind() != BK::column || e.get_index() < 0) return false;
            i = size_t(e.get_index());
            p = p->in.get();
            continue;
        }
        if (!p->in || p->in->types.size() < p->types.size()) return false;
        p = p->in.get();   // sort, limit, distinct, filter: the same columns
    }
    return false;
}

Expected<PlanP> Binder::set_query(QueryRef q, Scope* parent, std::vector<BExprP>* corr)
{
    LOGOS_TRY(auto l, query(q.left(), parent, corr));
    LOGOS_TRY(auto r, query(q.right(), parent, corr));
    const char* opname = q.op() == SetOp::union_ ? "UNION" : q.op() == SetOp::intersect ? "INTERSECT" : "EXCEPT";
    if (l->types.size() != r->types.size()) {
        return sql_error("42601", std::format("each {} query must have the same number of columns", opname));
    }
    std::vector<SqlType> types;
    std::vector<bool> explicit_cols;
    bool cast_l = false, cast_r = false;
    for (size_t i = 0; i < l->types.size(); i++) {
        auto t = result_common_type(l->types[i], r->types[i]);
        if (!t) {
            return sql_error("42804", std::format("{} types {} and {} cannot be matched", opname, tname(l->types[i]),
                                                  tname(r->types[i])));
        }
        // An array's elements' type kept; H-R9: an unknown side takes the
        // other's mod (a range's or multirange's type is its mod: it was lost,
        // '[1,1]' not made canonical).
        // (A typmod is kept only when both sides have it: varchar(3) beside ''
        // is varchar.)
        const bool rng = t->id == TypeId::range || t->id == TypeId::multirange;
        const int32_t mod = l->types[i] == r->types[i] ? l->types[i].mod
                          : rng && l->types[i].id == TypeId::unknown ? r->types[i].mod
                          : rng && r->types[i].id == TypeId::unknown ? l->types[i].mod : -1;
        SqlType ct{t->id, mod, t->elem};
        if (collatable(ct)) {
            // G15: the columns' collations, both implicit (select_common_collation;
            // UNION ALL takes a conflict, the others fail).
            CollState st;
            const Plan* sides[2] = {l.get(), r.get()};
            for (const Plan* sp: sides) {
                const auto& side = sp->types[i];
                if (!collatable(side)) continue;
                const uint8_t how = coll_explicit_of(sp, i) ? uint8_t(CollExplicit) : uint8_t(CollImplicit);
                coll_merge(st, {side.coll == CollIndeterminate ? uint16_t(0) : side.coll, how, 0, 0, 0});
            }
            if (st.how == CollClash) {
                auto err = sql_error("42P21", std::format("collation mismatch between explicit collations \"{}\" and \"{}\"",
                                                          collation_desc(st.coll).name, collation_desc(st.coll2).name));
                // H-R10: at the right side's COLLATE (PostgreSQL's location of its column).
                if (r->kind == PK::project && i < r->exprs.size() && r->exprs[i]->get_coll_how() == CollExplicit && r->exprs[i]->get_coll_pos()
                    && !view_depth_) {
                    return Unexpected(with_position(std::move(err.error()), uint32_t(r->exprs[i]->get_coll_pos())));
                }
                return err;
            }
            explicit_cols.resize(i + 1);
            explicit_cols[i] = st.how == CollExplicit;
            if (st.how == CollConflict && !(q.op() == SetOp::union_ && q.all())) {
                return sql_error_detail_hint("42P21", std::format("collation mismatch between implicit collations \"{}\" and \"{}\"",
                                                                  collation_desc(st.coll).name, collation_desc(st.coll2).name),
                                             "", "You can choose the collation by applying the COLLATE clause to one or both expressions.");
            }
            ct.coll = st.how == CollExplicit ? st.coll
                    : st.how == CollConflict || l->types[i].coll == CollIndeterminate || r->types[i].coll == CollIndeterminate
                    ? CollIndeterminate : st.coll;
        }
        types.push_back(ct);
        cast_l |= l->types[i] != ct;
        cast_r |= r->types[i] != ct;
    }
    auto conform = [&](PlanP p) -> Expected<PlanP> {
        std::vector<BExprP> cols;
        for (size_t i = 0; i < types.size(); i++) {
            LOGOS_TRY(auto c, coerce(colref(int(i), p->types[i]), types[i]));
            cols.push_back(c);
        }
        return project(p, cols, p->names);
    };
    if (cast_l) {
        LOGOS_TRY(l, conform(l));
    }
    if (cast_r) {
        LOGOS_TRY(r, conform(r));
    }
    if (!q.all()) {
        for (const auto& t: types) {
            LOGOS_TRY_VOID(needs_equality(t));
        }
    }
    auto p = std::make_shared<Plan>();
    p->kind = PK::setop;
    p->setop = q.op();
    p->all = q.all();
    p->in = l;
    p->in2 = r;
    p->types = types;
    p->names = l->names;
    if (std::ranges::contains(explicit_cols, true)) {
        explicit_cols.resize(types.size());
        p->coll_explicit = std::move(explicit_cols);
    }
    return p;
}

Expected<PlanP> Binder::query(QueryRef q, Scope* parent, std::vector<BExprP>* corr)
{
    // A query nests through CTEs and FROM items with large frames between
    // the expressions' checks (Q-R31: a chain of 2100 CTEs overflowed).
    if (stack_too_deep()) [[unlikely]] return stack_depth_error();
    // G16: FOR UPDATE | SHARE reads its tables by their UPDATE policies too.
    struct LockingGuard {
        bool& v;
        bool saved;
        ~LockingGuard() { v = saved; }
    } locking_guard{locking_, std::exchange(locking_, q.locking() || std::exchange(view_locking_, false))};
    // WITH: its CTEs are visible in the query, each to the ones after it.
    const size_t env_size = cte_env_.size();
    std::vector<std::unique_ptr<CteDef>> defs;
    for (const auto& c: q.with()) {
        if (c.modifies()) {
            cte_env_.resize(env_size);
            return sql_error_at("0A000", "WITH clause containing a data-modifying statement must be at the top level", uint32_t(c.pos()));
        }
        for (const auto& d: defs) {
            if (d->name == c.name()) {
                cte_env_.resize(env_size);
                return sql_error("42712", std::format("WITH query name \"{}\" specified more than once", c.name()));
            }
        }
        auto d = std::make_unique<CteDef>();
        d->name = c.name();
        d->cols = c.cols().strings();
        d->q = c.query();
        d->recursive = q.recursive();
        d->parent = parent;
        d->corr = corr;
        d->env = cte_env_;
        cte_env_.push_back(d.get());
        defs.push_back(std::move(d));
    }
    auto r = [&]() -> Expected<PlanP> {
        if (q.op() != SetOp::none) {
            LOGOS_TRY(auto p, set_query(q, parent, corr));
            // ORDER BY and LIMIT of a set operation: its output columns.
            if (!q.order().empty()) {
                auto srt = std::make_shared<Plan>();
                srt->kind = PK::sort;
                srt->in = p;
                srt->types = p->types;
                srt->names = p->names;
                for (const auto& o: q.order()) {
                    int col = -1;
                    LOGOS_TRY_VOID(no_other_constant(o.expr(), "ORDER BY"));
                    if (is_int_literal(o.expr())) {
                        const long n = std::strtol(std::string(o.expr().text()).c_str(), nullptr, 10);
                        if (n < 1 || size_t(n) > p->types.size()) {
                            return sql_error("42P10", std::format("ORDER BY position {} is not in select list", n));
                        }
                        col = int(n - 1);
                    }
                    else if (o.expr().kind() == EK::column && o.expr().qual().empty()) {
                        for (size_t i = 0; i < p->names.size(); i++) {
                            if (p->names[i] == o.expr().text()) {
                                col = int(i);
                                resolved(o.expr().id(), Resolution{.kind = Resolution::K::output, .col = col, .level = q.id()});   // M3 Q1
                                break;
                            }
                        }
                    }
                    if (col < 0) {
                        return sql_error("0A000", "invalid UNION/INTERSECT/EXCEPT ORDER BY clause");
                    }
                    LOGOS_TRY_VOID(key_collation_ok(*colref(col, p->types[size_t(col)]), 0));   // G15
                    srt->exprs.push_back(colref(col, p->types[size_t(col)]));
                    srt->desc.push_back(o.desc());
                    srt->nulls_first.push_back(o.nulls() == 0 ? o.desc() : o.nulls() == 1);
                }
                p = srt;
            }
            if (q.limit() || q.offset()) {
                auto l = std::make_shared<Plan>();
                l->kind = PK::limit;
                l->in = p;
                l->types = p->types;
                l->names = p->names;
                if (q.with_ties()) {
                    if (q.order().empty()) return sql_error("42601", "WITH TIES cannot be specified without ORDER BY clause");
                    l->with_ties = true;
                    l->exprs = p->exprs;   // the sort's: its columns
                }
                Scope none;
                if (q.limit()) {
                    LOGOS_TRY(l->limit, expr(q.limit(), none));
                    LOGOS_TRY(l->limit, coerce(l->limit, SqlType{TypeId::int8}));
                }
                if (q.offset()) {
                    LOGOS_TRY(l->offset, expr(q.offset(), none));
                    LOGOS_TRY(l->offset, coerce(l->offset, SqlType{TypeId::int8}));
                }
                p = l;
            }
            return p;
        }
        if (q.is_values()) {
            const size_t width = q.values()[0].size();
            std::vector<std::vector<BExprP>> rows;
            Scope s;
            s.parent = parent;
            s.corr = corr;
            s.query = q.id();
            s.no_aggs = "VALUES";
            for (const auto& row: q.values()) {
                if (row.size() != width) {
                    return sql_error("42601", "VALUES lists must all be the same length");
                }
                std::vector<BExprP> r;
                for (const auto& e: row) {
                    LOGOS_TRY(auto b, expr(e, s));
                    r.push_back(b);
                }
                rows.push_back(std::move(r));
            }
            auto p = std::make_shared<Plan>();
            p->kind = PK::values;
            for (size_t c = 0; c < width; c++) {
                std::vector<BExprP> col;
                for (auto& r: rows) col.push_back(r[c]);
                LOGOS_TRY(col, unify(std::move(col), "VALUES"));
                for (size_t i = 0; i < rows.size(); i++) rows[i][c] = col[i];
                SqlType ct = col[0]->get_type();
                if (collatable(ct)) {
                    // H-R10: the column's collation over its rows (select_common_collation:
                    // explicit ones that differ fail, implicit ones that differ leave none).
                    CollState st;
                    for (const auto& x: col) coll_merge(st, coll_state(*x));
                    if (st.how == CollClash) {
                        auto err = sql_error("42P21", std::format("collation mismatch between explicit collations \"{}\" and \"{}\"",
                                                                  collation_desc(st.coll).name, collation_desc(st.coll2).name));
                        if (st.pos2 && !view_depth_) return Unexpected(with_position(std::move(err.error()), uint32_t(st.pos2)));
                        return err;
                    }
                    ct.coll = st.how == CollConflict ? CollIndeterminate : st.coll;
                    if (st.how == CollExplicit) {
                        p->coll_explicit.resize(width);
                        p->coll_explicit[c] = true;
                    }
                }
                p->types.push_back(ct);
                p->names.push_back(std::format("column{}", c + 1));
            }
            p->rows = std::move(rows);
            if (!q.order().empty() || q.limit() || q.offset()) {
                return sql_error("0A000", "ORDER BY and LIMIT of VALUES are not supported");
            }
            return p;
        }
        return select(q, parent, corr);
    }();
    cte_env_.resize(env_size);
    if (resolutions && r) [[unlikely]] resolutions->outputs[q.id()] = (*r)->names;   // M3 Q2
    return r;
}

Expected<PlanP> Binder::bind_query(QueryRef q)
{
    if (check_l4.load(std::memory_order_relaxed)) [[unlikely]] return bind_query_l4(q);
    return check_resolutions.load(std::memory_order_relaxed) ? bind_query_checked(q) : query(q, nullptr, nullptr);
}

// M3 Q1's law (tests): the query bound with a record (the caller's, a CREATE VIEW's,
// else one of its own), then each name it resolved found in the record.
Expected<PlanP> Binder::bind_query_checked(QueryRef q)
{
    Resolutions own;
    Resolutions* const callers = resolutions;
    Resolutions& rec = callers ? *callers : own;
    resolutions = &rec;
    auto p = query(q, nullptr, nullptr);
    resolutions = callers;
    if (!p) return p;
    if (auto m = resolutions_missing(q, rec, [&](const std::string& n) { return user_named(n); }); !m.empty()) {
        return sql_error("XX000", std::format("M3 Q1: the binder's record misses {}", m));
    }
    if (resolutions_seen) resolutions_seen(q, rec, st_.catalog().cat());
    LOGOS_TRY_VOID(query_round_trip(q, rec, **p));
    return p;
}

Expected<BExprP> Binder::array_assignment(BExprP a, BExprP v, std::span<const ExprRef> subs, const std::string& col, Scope& s)
{
    if (a->get_type().id != TypeId::array) {
        return sql_error("42804", std::format("cannot subscript type {} because it does not support subscripting", tname(a->get_type())));
    }
    const bool slice = std::ranges::any_of(subs, [](ExprRef x) { return x.star(); });
    if (subs.size() > size_t(MaxArrayDims)) {
        return sql_error("54000", std::format("number of array dimensions ({}) exceeds the maximum allowed ({})", subs.size(), MaxArrayDims));
    }
    {
        const SqlType want = slice ? a->get_type() : a->get_type().element();
        auto c = coerce_assign(v, want, col);
        if (!c && sqlstate(c.error()) == "42804") {   // transformAssignmentSubscripts' words
            auto err = sql_error_detail_hint("42804", std::format("subscripted assignment to \"{}\" requires type {} but expression is of type {}", col,
                                                                     tname(want), tname(v->get_type())),
                                                "", "You will need to rewrite or cast the expression.");
            if (subs.empty() || !subs[0].pos()) return err;
            return Unexpected(with_position(std::move(err.error()), uint32_t(subs[0].pos())));
        }
        LOGOS_TRY(v, std::move(c));
    }
    std::vector<BExprP> args{a, v};
    auto bound = [&](ExprRef x) -> Expected<BExprP> {
        if (!x) return constant(Value::of_int(TypeId::int8, ArrayNoBound), SqlType{TypeId::int8});
        LOGOS_TRY(auto i, expr(x, s));
        return subscript_int(i);
    };
    for (ExprRef x: subs) {
        if (slice && !x.star()) {   // i as 1:i
            args.push_back(constant(Value::of_int(TypeId::int4, 1), SqlType{TypeId::int4}));
            LOGOS_TRY(auto i, bound(x.args()[0]));
            args.push_back(i);
            continue;
        }
        LOGOS_TRY(auto lo, bound(x.args()[0]));
        args.push_back(lo);
        if (slice) {
            LOGOS_TRY(auto hi, bound(x.args()[1]));
            args.push_back(hi);
        }
    }
    return call(slice ? Fn::array_set_slice : Fn::array_set, a->get_type(), std::move(args));
}

Expected<BExprP> Binder::bind_array_assignment(SqlType type, BExprP v, Exprs subs, const std::string& col,
                                               BExprP base)
{
    Scope s;
    s.no_aggs = "VALUES";
    // H-R8: t(a[1], a[2]): the earlier item's array the later's base.
    if (!base) base = constant(Value::null_of(type.id), type);
    const std::vector<ExprRef> refs(subs.begin(), subs.end());
    return array_assignment(std::move(base), std::move(v), refs, col, s);
}

// G12: generate_subscripts(a, d[, reverse]) as generate_series(lower, upper)
// (reverse, a constant: (upper, lower, -1)); false: not its arguments.
Expected<bool> Binder::subscripts_as_series(std::vector<BExprP>& args)
{
    if (args[0]->get_type().id != TypeId::array || !(is_unknown(args[1]) || is_integer(args[1]->get_type().id))) return false;
    LOGOS_TRY(args[1], coerce(args[1], SqlType{TypeId::int4}));
    bool reverse = false;
    if (args.size() == 3) {
        if (!(is_unknown(args[2]) || args[2]->get_type().id == TypeId::boolean)) return false;
        LOGOS_TRY(args[2], coerce(args[2], SqlType{TypeId::boolean}));
        if (args[2]->get_kind() != BK::constant) return sql_error("0A000", "generate_subscripts' reverse must be a constant here");
        reverse = !args[2]->get_val().null && args[2]->get_val().b;
    }
    const SqlType i4{TypeId::int4};
    auto lo = call(Fn::array_lower, i4, {args[0], args[1]});
    auto hi = call(Fn::array_upper, i4, {args[0], args[1]});
    if (reverse) args = {hi, lo, constant(Value::of_int(TypeId::int4, -1), i4)};
    else args = {lo, hi};
    return true;
}

Expected<BExprP> Binder::bind_scalar(ExprRef e, const char* what)
{
    Scope s;
    s.no_aggs = what;
    return expr(e, s);
}

Expected<BExprP> Binder::bind_over_tables(ExprRef e, const Table& t, const std::string& alias, const std::string& alias2)
{
    Scope s;
    s.no_aggs = "ON CONFLICT DO UPDATE";
    const int n = int((target_view ? *target_view->table : t).cols.size());
    // G7b2: `excluded`'s columns too (PostgreSQL's)
    LOGOS_TRY_VOID(push_target(s, t, alias, 0, target_read));
    LOGOS_TRY_VOID(push_target(s, t, alias2, n, target_read));
    s.width = 2 * n;
    return expr(e, s);
}

Expected<Binder::Returning> Binder::bind_returning(Items items, const Table& t, const std::string& alias)
{
    Scope s;
    s.no_aggs = "RETURNING";
    LOGOS_TRY_VOID(push_target(s, t, alias, 0, target_read));   // G7b2
    const Rel& rel = s.rels[0];
    if (returning_extra) {
        Rel x;
        x.alias = returning_extra->alias;
        x.cols = returning_extra->cols;
        x.types = returning_extra->types;
        x.hidden.assign(x.cols.size(), false);
        x.offset = s.width;
        s.width += int(x.cols.size());
        for (size_t c = 0; c < x.cols.size(); c++) s.star.emplace_back(1, int(c));
        s.rels.push_back(std::move(x));
    }
    Returning r;
    for (const ItemRef it: items) {
        if (it.star()) {
            if (!it.star_qual().empty() && !qual_matches(s.rels[0], it.star_qual())) {
                return it.pos() && !view_depth_ ? Unexpected(with_position(std::move(missing_rte(it.star_qual(), s).error()), uint32_t(it.pos())))
                                                  : missing_rte(it.star_qual(), s);
            }
            const Rel& tr = s.rels[0];
            for (size_t c = 0; c < tr.cols.size(); c++) {
                BExprP e;
                if (!tr.exprs.empty()) {
                    tr.mark(c);
                    e = tr.exprs[c];
                }
                else {
                    e = mk(BK::column, tr.types[c]);
                    e->set_index(int(c));
                    set_key(*e);
                }
                r.exprs.push_back(e);
                r.names.push_back(tr.cols[c]);
                r.types.push_back(tr.types[c]);
            }
            continue;
        }
        LOGOS_TRY(auto e, expr(it.expr(), s));
        r.names.push_back(it.alias().empty() ? col_name(*e, it.expr()) : std::string(it.alias()));
        r.types.push_back(e->get_type().id == TypeId::unknown ? SqlType{TypeId::text} : e->get_type());
        if (e->get_type().id == TypeId::unknown) {
            LOGOS_TRY(e, coerce(e, SqlType{TypeId::text}));
        }
        r.exprs.push_back(e);
    }
    (void)rel;
    return r;
}
namespace binder_impl {

ExprRef first_subquery_of(ExprRef e)
{
    if (e.kind() == EK::in_query || e.kind() == EK::exists || e.kind() == EK::subquery) return e;
    for (ExprRef a: e.args()) {
        if (ExprRef q = a ? first_subquery_of(a) : ExprRef{}) return q;
    }
    if (ExprRef q = e.else_() ? first_subquery_of(e.else_()) : ExprRef{}) return q;
    return e.filter() ? first_subquery_of(e.filter()) : ExprRef{};
}

bool has_subquery(ExprRef e)
{
    return bool(first_subquery_of(e));
}
}   // namespace binder_impl

ExprRef first_subquery(ExprRef e)
{
    return first_subquery_of(e);
}

bool expr_has_subquery(ExprRef e)
{
    return has_subquery(e);
}

Expected<BExprP> Binder::domain_checked(BExprP v, const UserType& d, int mode)
{
    std::vector<const UserType*> chain{&d};
    std::vector<std::shared_ptr<const UserType>> keep;
    while (chain.front()->parent) {
        auto p = st_.catalog().user_type_by_rid(chain.front()->parent);
        if (!p) break;
        keep.push_back(p);
        chain.insert(chain.begin(), p.get());
    }
    Table pt;
    pt.name = d.name;
    Column vc;
    vc.name = "value";
    vc.type = mode ? v->get_type().element() : v->get_type();
    pt.cols.push_back(vc);
    auto c = mk(BK::call, mode == 2 ? SqlType{TypeId::boolean} : v->get_type());
    c->set_fn(Fn::domain_check);
    c->set_name(d.name);
    c->set_index(mode);
    c->set_val(Value::of_int(TypeId::int8, int64_t(d.oid)));   // S6b2: its domain, for its errors' places
    if (collatable(c->get_type()) && d.base.coll && d.base.coll != CollIndeterminate) {
        // G15: a domain's COLLATE the coercion's (CoerceToDomain's typcollation), implicit.
        c->set_type_coll(d.base.coll);
        c->set_coll(v->get_type().coll);
        c->set_coll_set(true);
    }
    std::vector<BExprP> args{std::move(v)}, names;
    for (const auto* x: chain) {
        c->set_flag(c->get_flag() || x->not_null);
        for (const auto& k: x->checks) {
            LOGOS_TRY(auto ce, bind_check_over(*k.expr, pt));
            args.push_back(std::move(ce));
            names.push_back(constant(Value::of_text(TypeId::text, pool_.keep(k.name)), SqlType{TypeId::text}));
        }
    }
    c->set_args(std::move(args));
    c->set_items(std::move(names));
    set_key(*c);
    return c;
}

Expected<BExprP> Binder::bind_field_assignment(SqlType type, BExprP base, NameRefs path, size_t k, BExprP value,
                                               const std::string& col)
{
    if (!base) base = constant(Value::null_of(type.id), type);
    const auto* tn = type.id == TypeId::record ? record_shape_name(type.mod) : nullptr;
    if (!tn) {
        return sql_error("42804", std::format("cannot assign to field \"{}\" of column \"{}\" because its type {} is not a composite type",
                                              path[k], col, tname(type)));
    }
    const auto fields = record_shape_fields(type.mod);
    size_t i = 0;
    while (i < fields.size() && fields[i].name != path[k]) i++;
    if (i == fields.size()) {
        return sql_error("42703", std::format("cannot assign to field \"{}\" of column \"{}\" because there is no such column in data type {}",
                                              path[k], col, tn->name));
    }
    auto at = constant(Value::of_int(TypeId::int4, int64_t(i)), SqlType{TypeId::int4});
    BExprP v;
    if (k + 1 < path.size()) {
        auto sub = call(Fn::record_field, fields[i].type, {base, at});
        LOGOS_TRY(v, bind_field_assignment(fields[i].type, sub, path, k + 1, std::move(value), col));
    }
    else {
        LOGOS_TRY(v, coerce_assign(std::move(value), fields[i].type, fields[i].name));
    }
    return call(Fn::record_set, type, {base, at, v});
}

Expected<void> Binder::literal_domain_check(const BExprP& v, uint64_t domain, bool elements, Pos pos)
{
    if (!v || v->get_kind() != BK::constant) return {};
    auto d = st_.catalog().user_type_by_rid(domain);
    if (!d) return {};
    LOGOS_TRY(auto c, domain_checked(v, *d, elements ? 1 : 0));
    std::vector<Value> none;
    Ctx ctx{&st_, pool_, none, {}, {}, {}};
    if (auto r = eval(*c, RowRef{}, ctx); !r) {
        if (pos && !view_depth_) return Unexpected(with_position(std::move(r.error()), uint32_t(pos)));
        return Unexpected(std::move(r.error()));
    }
    return {};
}

Expected<BExprP> Binder::bind_check_over(ExprRef x, const Table& t)
{
    LOGOS_TRY(auto e, bind_over_base(x, t, "", nullptr, "check constraints"));
    return boolean(e, "CHECK");
}
namespace binder_impl {

struct BuiltinProc {
    std::string_view name;
    int16_t nargs, ndefaults;
    bool variadic;
};
constexpr BuiltinProc BuiltinProcs[] = {
#include "../types/pg_builtin_procs.inc"
};
}   // namespace binder_impl

bool pg_builtin_function_named(std::string_view name) noexcept
{
    return std::ranges::binary_search(BuiltinProcs, name, {}, &BuiltinProc::name);
}

Unexpected missing_function(std::string_view signature, std::string_view name, size_t nargs)
{
    // func_lookup_failure_details: no function of the name, none of the
    // number of arguments (defaults and VARIADIC's), none of the types.
    const auto [lo, hi] = std::ranges::equal_range(BuiltinProcs, name, {}, &BuiltinProc::name);
    std::string_view detail = "There is no function of that name.";
    // A name qualified by a schema other than pg_catalog: no function of it
    // there, and nothing to add (PostgreSQL 19's FGC_SCHEMA_GIVEN).
    const auto call = signature.substr(0, signature.find('('));
    if (const auto dot = call.rfind('.'); dot != std::string_view::npos && call.substr(0, dot) != "pg_catalog") {
        return sql_error("42883", std::format("function {} does not exist", signature));
    }
    if (lo != hi) {
        detail = "No function of that name accepts the given number of arguments.";
        for (auto it = lo; it != hi; ++it) {
            const auto n = int64_t(nargs);
            if (it->nargs == n || (it->variadic && it->nargs <= n) || (it->nargs > n && n + it->ndefaults >= it->nargs)) {
                detail = "No function of that name accepts the given argument types.";
                break;
            }
        }
    }
    return sql_error_detail_hint("42883", std::format("function {} does not exist", signature), detail,
                                 detail.starts_with("No function of that name accepts the given argument types")
                                     ? "You might need to add explicit type casts." : "");
}
namespace binder_impl {

// inline_function's conditions (an SQL function of one SELECT of one item, no
// FROM; not SECURITY DEFINER, SETOF, of a record, of a SET clause), its body
// bound with its arguments as parameters and by their names.
bool inlined_immutable(StoreAccess& st, const Function& f, int depth)
{
    if (depth > 16 || f.language != "sql" || f.definer || f.setof || f.ret_void || f.trigger || !f.cols.empty() || f.body_kind == 'a') {
        return false;
    }
    auto stmts = parse_sql(f.body_kind == 'r' ? "SELECT " + f.body : f.body);
    if (!stmts || stmts->size() != 1 || (*stmts)[0]->kind != SK::select || !statement_query(*(*stmts)[0])) return false;
    const QueryRef q = *statement_query(*(*stmts)[0]);
    if (q.op() != SetOp::none || q.is_values() || q.items().size() != 1 || !q.items()[0].expr() || !q.from().empty() || q.where() ||
        !q.group().empty() || q.having() || !q.order().empty() || q.limit() || q.offset() || q.distinct() || !q.with().empty()) {
        return false;
    }
    Table t;
    std::vector<SqlType> params;
    for (const auto& a: f.args) {
        if (a.mode == 'o') continue;
        params.push_back(a.type);
        Column c;
        c.name = a.name;
        c.type = a.type;
        t.cols.push_back(std::move(c));
    }
    TextPool pool;
    Binder b(st, pool, params);
    auto x = b.bind_over_table(q.items()[0].expr(), t, "");
    return x && immutable_in(**x, &st, depth + 1);
}
}   // namespace binder_impl

bool immutable_after_planning(StoreAccess& st, const BExpr& e, int depth)
{
    return immutable_in(e, &st, depth);
}

bool immutable_expr(const BExpr& e)
{
    return immutable_in(e, nullptr, 0);
}
namespace binder_impl {

bool immutable_in(const BExpr& e, StoreAccess* inline_st, int depth)
{
    if (e.get_kind() == BK::call) {
        switch (e.get_fn()) {
            case Fn::now_fn: case Fn::stmt_now: case Fn::random: case Fn::uuid_random: case Fn::uuidv7:
            case Fn::array_shuffle: case Fn::array_sample: case Fn::advisory:
            case Fn::nextval: case Fn::currval: case Fn::lastval:
            case Fn::setval: case Fn::seq_last_value: case Fn::current_setting: case Fn::set_config: case Fn::session_fact:
            case Fn::relation_size: case Fn::database_size: case Fn::reg_in: case Fn::to_reg: case Fn::format_type:
            case Fn::get_userbyid: case Fn::table_is_visible: case Fn::type_is_visible: case Fn::object_visible:
            case Fn::notify: case Fn::backend_pid: case Fn::export_snapshot: case Fn::trigger_depth: case Fn::sleep: case Fn::cancel_backend: case Fn::reload_conf:
            case Fn::terminate_backend: case Fn::to_timestamp_fmt: case Fn::to_date_fmt: case Fn::age: case Fn::xid_age:
                return false;
            case Fn::user:
                if (!e.get_ufn()) return false;
                if (e.get_ufn()->volatility != 'i' && !(inline_st && inlined_immutable(*inline_st, *e.get_ufn(), depth))) return false;
                break;
            case Fn::ts_fn:   // FTS4: the forms of the session's configuration are stable
                if (e.get_args().empty() || e.get_args()[0]->get_kind() != BK::constant || !tsearch::immutable(int(e.get_args()[0]->get_val().i))) return false;
                break;
            default: break;
        }
    }
    if (e.get_kind() == BK::cast && !e.get_args().empty()) {
        // A date's or a time's text in or out (the session's DateStyle, TimeZone): stable.
        const TypeId from = e.get_args()[0]->get_type().id, to = e.get_type().id;
        const auto dt = [](TypeId t) { return is_datetime(t) || t == TypeId::interval; };
        if ((dt(to) && is_string(from)) || (dt(from) && is_string(to)) || (from == TypeId::timestamptz) != (to == TypeId::timestamptz)) {
            if (dt(from) || dt(to)) return false;
        }
    }
    if (e.get_kind() == BK::exists || e.get_kind() == BK::scalar_sub || e.get_kind() == BK::in_sub || e.get_kind() == BK::array_sub || e.get_kind() == BK::srf) return false;
    for (const auto& a: e.get_args()) {
        if (a && !immutable_in(*a, inline_st, depth)) return false;
    }
    if (e.get_else() && !immutable_in(*e.get_else(), inline_st, depth)) return false;
    for (const auto& a: e.get_items()) {
        if (a && !immutable_in(*a, inline_st, depth)) return false;
    }
    return true;
}
}   // namespace binder_impl

Expected<BExprP> Binder::bind_generated(const Table& t, size_t col, bool validate)
{
    const Column& c = t.cols[col];
    if (validate) {
        if (ExprRef q = first_subquery(*c.generated)) {
            return sql_error_at("0A000", "cannot use subquery in column generation expression", uint32_t(q.pos()));
        }
        // A generated column read: PostgreSQL's 42P17, at the reference.
        // H-R4: a system column other than tableoid too (cookDefault's).
        std::string bad, sys;
        Pos bad_pos{}, sys_pos{};
        auto walk = [&](this auto& self, ExprRef x) -> void {
            if (x.kind() == EK::column && bad.empty()) {
                const int i = t.find(x.text());
                if (i >= 0 && t.cols[size_t(i)].generated) {
                    bad = x.text();
                    bad_pos = x.pos();
                }
                if (i < 0 && sys.empty() && (x.text() == "ctid" || x.text() == "xmin" || x.text() == "xmax" || x.text() == "cmin" || x.text() == "cmax")) {
                    sys = x.text();
                    sys_pos = x.pos();
                }
            }
            for (const auto& a: x.args()) {
                if (a) self(a);
            }
            if (x.else_()) self(x.else_());
        };
        walk(*c.generated);
        if (!sys.empty()) {
            return sql_error_at("42P17", std::format("cannot use system column \"{}\" in column generation expression", sys), uint32_t(sys_pos));
        }
        if (!bad.empty()) {
            auto err = sql_error_detail("42P17", std::format("cannot use generated column \"{}\" in column generation expression", bad),
                                        "A generated column cannot reference another generated column.");
            if (bad_pos) return Unexpected(with_position(std::move(err.error()), uint32_t(bad_pos)));
            return err;
        }
    }
    if (validate && c.gen_kind == 'v') {
        // H-R4: CheckAttributeType's for a virtual one.
        if (c.domain) return sql_error("0A000", std::format("virtual generated column \"{}\" cannot have a domain type", c.name));
        const SqlType et = c.type.id == TypeId::array ? c.type.element() : c.type;
        if (et.id == TypeId::enum_ || (et.id == TypeId::record && record_shape_name(et.mod)) || et.id == TypeId::range) {
            // A range's: the user's (an OID past FirstNormalObjectId), not a built-in one.
            const bool user = et.id != TypeId::range || range_desc(et.mod).oid >= 16384;
            if (user) {
                return sql_error_detail("0A000", std::format("virtual generated column \"{}\" cannot have a user-defined type", c.name),
                                        "Virtual generated columns that make use of user-defined types are not yet supported.");
            }
        }
    }
    LOGOS_TRY(auto e, bind_over_base(*c.generated, t, "", nullptr, "column generation expressions"));
    if (validate && c.gen_kind == 'v') {
        // H-R4: check_virtual_generated_security's: no user-defined function.
        const BExpr* user = nullptr;
        auto find = [&](this auto& self, const BExpr& x) -> void {
            if (user) return;
            if (x.get_kind() == BK::call && x.get_fn() == Fn::user) {
                user = &x;
                return;
            }
            for (const auto& a: x.get_args()) {
                if (a) self(*a);
            }
            if (x.get_lhs()) self(*x.get_lhs());
            if (x.get_else()) self(*x.get_else());
            for (const auto& a: x.get_items()) {
                if (a) self(*a);
            }
        };
        find(*e);
        if (user) {
            Pos at{};
            auto where = [&](this auto& self, ExprRef x) -> void {
                if (at) return;
                if (x.kind() == EK::func && user->get_ufn() && x.op() == user->get_ufn()->name) {
                    at = x.pos();
                    return;
                }
                for (const auto& a: x.args()) {
                    if (a) self(a);
                }
                if (x.else_()) self(x.else_());
            };
            where(*c.generated);
            auto err = sql_error_detail("0A000", "generation expression uses user-defined function",
                                        "Virtual generated columns that make use of user-defined functions are not yet supported.");
            if (at) return Unexpected(with_position(std::move(err.error()), uint32_t(at)));
            return err;
        }
    }
    if (validate && !immutable_expr(*e)) return sql_error("42P17", "generation expression is not immutable");
    return coerce_assign(e, c.type, c.name);
}

Expected<BExprP> Binder::bind_index_part(ExprRef e, const Table& t, bool predicate, bool validate, Pos at)
{
    const char* what = predicate ? "index predicate" : "index expression";
    if (validate) {
        if (ExprRef q = first_subquery(e)) {
            return sql_error_at("0A000", std::format("cannot use subquery in {}", what), uint32_t(q.pos()));
        }
    }
    LOGOS_TRY(auto b, bind_over_base(e, t, "", nullptr, predicate ? "index predicates" : "index expressions"));
    if (predicate) {
        LOGOS_TRY(b, boolean(b, "WHERE", e.pos()));
    }
    if (validate && !immutable_expr(*b)) {
        auto err = sql_error("42P17", std::format("functions in {} must be marked IMMUTABLE", what));
        if (at) return Unexpected(with_position(std::move(err.error()), uint32_t(at)));
        return err;
    }
    return b;
}

Expected<Binder::Checks> Binder::bind_checks(const Table& t)
{
    Checks r;
    // G4: the generated columns' values first, named "\x02<column>" (check_row
    // writes them into the row; the checks then see them).
    for (size_t i = 0; i < t.cols.size(); i++) {
        if (!t.cols[i].generated) continue;
        LOGOS_TRY(auto e, bind_generated(t, i, false));
        r.emplace_back(std::format("\x02{}", i), e);
    }
    // G3b: the columns' domains' constraints first (a domain's base domain's
    // before its own), named "\x01<domain>\x01<constraint>" (empty: NOT NULL).
    for (size_t i = 0; i < t.cols.size(); i++) {
        const auto& col = t.cols[i];
        if (!col.domain_elem) continue;
        auto d = st_.catalog().user_type_by_rid(col.domain_elem);
        if (!d) continue;
        auto v = mk(BK::column, col.type);
        v->set_index(int(i));
        set_key(*v);
        LOGOS_TRY(auto e, domain_checked(v, *d, 2));
        r.emplace_back(std::format("\x01{}\x01", d->name), e);
    }
    for (const auto& col: t.cols) {
        if (!col.domain) continue;
        std::vector<std::shared_ptr<const UserType>> chain;
        for (auto d = st_.catalog().user_type_by_rid(col.domain); d; d = d->parent ? st_.catalog().user_type_by_rid(d->parent) : nullptr) {
            chain.insert(chain.begin(), d);
        }
        // (H-R3: an array's elements: their domain's checks, by domain_check.)
        for (const auto& d: chain) {
            auto one = [&](const ExprH& check, const std::string& name) -> Expected<void> {
                LOGOS_TRY(auto e, bind_check_over(*domain_check_over(check, col.name), t));
                // PostgreSQL's messages name the column's domain (a base domain's checks too).
                // S6b2: the column's position after it, for its errors' places.
                r.emplace_back(std::format("\x01{}\x01{}\x01{}", chain.back()->name, name, &col - t.cols.data()), e);
                return {};
            };
            if (d->not_null) { LOGOS_TRY_VOID(one(nullptr, "")); }
            for (const auto& c: d->checks) { LOGOS_TRY_VOID(one(c.expr, c.name)); }
        }
    }
    for (const auto& c: t.checks) {
        LOGOS_TRY(auto e, bind_table_check(t, *c.expr));
        r.emplace_back(c.name, e);
    }
    return r;
}

Expected<BExprP> Binder::bind_table_check(const Table& t, ExprRef x)
{
    if (has_subquery(x)) {
        return sql_error("0A000", "cannot use subquery in check constraint");
    }
    Scope s;
    s.no_aggs = "check constraints";
    Rel rel;
    rel.alias = t.name;
    rel.schema = st_.catalog().schema_name(t.schema);
    for (const auto& col: t.cols) {
        rel.cols.push_back(col.name);
        rel.types.push_back(col.type);
    }
    rel.hidden.assign(rel.cols.size(), false);
    s.width = int(rel.cols.size());
    s.rels.push_back(std::move(rel));
    LOGOS_TRY(auto e, expr(x, s));
    return boolean(e, "CHECK");
}

// G7b2: a relation the statement reads, as the current user (a view's: as its owner).
void Binder::need_relation(uint64_t rid, char kind, std::string_view what, std::string_view name, std::shared_ptr<const Table> t,
                           std::shared_ptr<std::vector<uint8_t>> read)
{
    if (!st_.catalog().has_roles() && !collect_relations) return;   // the bootstrap superuser alone (a role made: plans bound again)
    PermNeed n;
    n.rid = rid;
    n.kind = kind;
    n.what = what;
    n.name = name;
    n.privs = priv::select;
    // FOR UPDATE | SHARE: UPDATE of a column too (ACL_SELECT_FOR_UPDATE).
    if (locking_ && kind == 'r') n.privs |= priv::update;
    n.read = std::move(read);
    n.table = std::move(t);
    if (auto as = perm_as()) n.as = *as;
    perms.push_back(std::move(n));
}

// CL8: a relation named through its schema needs the schema's USAGE
// (PostgreSQL's LookupExplicitNamespace); a view's own names were looked up
// at its creation. pg_catalog and information_schema: PUBLIC's.
void Binder::need_schema(uint64_t schema, uint32_t pos)
{
    if (!st_.catalog().has_roles() || !perm_as_.empty()) return;
    const std::string name = st_.catalog().schema_name(schema);
    if (name == "pg_catalog" || name == "information_schema" || SessionCatalog::is_temp_schema(name)) return;
    if (std::ranges::any_of(perms, [&](const PermNeed& x) { return x.kind == 'n' && x.rid == schema; })) return;
    PermNeed n;
    n.rid = schema;
    n.kind = 'n';
    n.what = "schema";
    n.name = name;
    n.privs = priv::usage;
    n.pos = pos ? pos : 1;
    perms.push_back(std::move(n));
}

void Binder::need_literal_schema(const BExpr& lit)
{
    if (!st_.catalog().has_roles() || !perm_as_.empty() || lit.get_val().null) return;
    const auto parts = name_parts(lit.get_val().s);
    if (parts.size() != 2) return;
    auto o = st_.catalog().schema_oid(parts[0]);
    if (!o) return;
    const auto it = literal_pos_.find(&lit);
    need_schema(*o, it != literal_pos_.end() ? uint32_t(it->second.second) : 0);
}

void Binder::need_function(const Function& f)
{
    if (!temp_function && SessionCatalog::is_temp_id(f.oid)) temp_function = &f;
    if (!st_.catalog().has_roles()) return;
    PermNeed n;
    n.rid = f.oid;
    n.kind = 'f';
    n.what = f.kind == 'p' ? "procedure" : "function";
    n.name = f.name;
    n.privs = priv::execute;
    if (auto as = perm_as()) n.as = *as;
    perms.push_back(std::move(n));
}

Expected<BExprP> Binder::bind_over_table(ExprRef e, const Table& t, const std::string& alias,
                                         std::shared_ptr<std::vector<uint8_t>> used, const char* clause)
{
    Scope s;
    s.no_aggs = clause;
    LOGOS_TRY_VOID(push_target(s, t, alias, 0, used ? std::move(used) : target_read));   // G7b2: the target's columns read
    return expr(e, s);
}

// N-R5: an expression of the table itself (a generation expression, a check,
// an index's, a policy's): over its own columns, whatever view the statement
// writes through (bind_over_table names them as the view does).
Expected<BExprP> Binder::bind_over_base(ExprRef e, const Table& t, const std::string& alias,
                                        std::shared_ptr<std::vector<uint8_t>> used, const char* clause)
{
    auto tv = std::exchange(target_view, nullptr);
    auto r = bind_over_table(e, t, alias, std::move(used), clause);
    target_view = std::move(tv);
    return r;
}

Expected<void> Binder::push_target(Scope& s, const Table& t, const std::string& alias, int offset, std::shared_ptr<std::vector<uint8_t>> used,
                                   std::vector<BExprP>* quals)
{
    const TargetView* tv = target_view.get();
    const Table& bt = tv ? *tv->table : t;
    Rel rel;
    rel.alias = alias.empty() ? bt.name : alias;
    if (alias.empty()) rel.schema = st_.catalog().schema_name(bt.schema);
    for (const auto& c: bt.cols) {
        rel.cols.push_back(c.name);
        rel.types.push_back(c.type);
    }
    rel.hidden.assign(rel.cols.size(), false);
    rel.offset = offset;
    // H-R4: its tableoid (a generation expression's, a check's); a table not
    // yet made has none (its 1 a placeholder: the definition's check only).
    rel.table_oid = bt.oid ? st_.catalog().pg_oid(bt.oid) : 0;
    if (!rel.table_oid) rel.table_oid = 1;
    const int width = offset + int(bt.cols.size());
    s.width = std::max(s.width, width);
    if (!tv) {
        rel.used = std::move(used);
        s.rels.push_back(std::move(rel));
        return {};
    }
    // P1a: the table's row named as the innermost view names it, then each
    // level's columns over it (PostgreSQL's ReplaceVarsFromTargetList), the
    // view's relations and functions as its owner's.
    rel.alias = tv->levels.back().ref;
    rel.schema = tv->levels.back().ref_schema;
    std::vector<BExprP> qs(tv->levels.size());
    for (size_t l = tv->levels.size(); l-- > 0;) {
        const ViewLevel& lv = tv->levels[l];
        const QueryRef q = *lv.view->query;
        if (level_used_) {
            rel.used = std::make_shared<std::vector<uint8_t>>(rel.cols.size(), uint8_t(0));
            (*level_used_)[l] = rel.used;
        }
        Scope ls;
        ls.no_aggs = "a view's select list";
        ls.width = width;
        ls.rels.push_back(std::move(rel));
        Rel next;
        auto saved = cte_env_;
        cte_env_.clear();
        view_depth_++;
        perm_as_.push_back(lv.view->security_invoker() ? AsInvoker : st_.catalog().owner_of(lv.view->oid));
        auto bound = [&]() -> Expected<void> {
            for (const ItemRef it: q.items()) {
                if (!it.expr()) {   // '*': the relation's columns
                    const Rel& in = ls.rels[0];
                    for (size_t c = 0; c < in.cols.size(); c++) {
                        in.mark(c);
                        next.types.push_back(in.types[c]);
                        next.exprs.push_back(in.exprs.empty() ? colref(in.offset + int(c), in.types[c], in.alias + "." + in.cols[c]) : in.exprs[c]);
                    }
                    continue;
                }
                LOGOS_TRY(auto e, expr(it.expr(), ls));
                if (e->get_type().id == TypeId::unknown) { LOGOS_TRY(e, coerce(e, SqlType{TypeId::text})); }
                next.types.push_back(e->get_type());
                next.exprs.push_back(std::move(e));
            }
            if (q.where() && quals) { LOGOS_TRY(qs[l], expr(q.where(), ls)); }
            return {};
        }();
        perm_as_.pop_back();
        view_depth_--;
        cte_env_ = std::move(saved);
        LOGOS_TRY_VOID(std::move(bound));
        next.cols = lv.cols;
        next.cols.resize(next.exprs.size());
        next.hidden.assign(next.cols.size(), false);
        next.offset = offset;
        if (l) {
            next.alias = tv->levels[l - 1].ref;
            next.schema = tv->levels[l - 1].ref_schema;
        }
        else {
            next.alias = alias.empty() ? lv.view->name : alias;
            if (alias.empty()) next.schema = st_.catalog().schema_name(lv.view->schema);
        }
        rel = std::move(next);
    }
    rel.used = std::move(used);
    s.rels.push_back(std::move(rel));
    if (quals) *quals = std::move(qs);
    return {};
}

Expected<std::vector<BExprP>> Binder::target_view_quals()
{
    Scope s;
    std::vector<BExprP> qs;
    LOGOS_TRY_VOID(push_target(s, *target_view->table, "", 0, nullptr, &qs));
    return qs;
}

Expected<std::vector<std::shared_ptr<std::vector<uint8_t>>>> Binder::target_view_reads()
{
    std::vector<std::shared_ptr<std::vector<uint8_t>>> r(target_view->levels.size());
    level_used_ = &r;
    Scope s;
    std::vector<BExprP> qs;
    auto ok = push_target(s, *target_view->table, "", 0, nullptr, &qs);
    level_used_ = nullptr;
    LOGOS_TRY_VOID(std::move(ok));
    return r;
}

// P1a: one level of an automatically updatable view (PostgreSQL's
// view_query_is_auto_updatable, view_col_is_auto_updatable).
const char* Binder::view_level(const View& v, bool check_cols, ViewLevel& out)
{
    const QueryRef q = *v.query;
    out.view = &v;
    if (q.distinct() || !q.distinct_on().empty()) return "Views containing DISTINCT are not automatically updatable.";
    if (!q.group().empty() || q.has_grouping_sets()) return "Views containing GROUP BY are not automatically updatable.";
    if (q.having()) return "Views containing HAVING are not automatically updatable.";
    if (q.op() != SetOp::none) return "Views containing UNION, INTERSECT, or EXCEPT are not automatically updatable.";
    if (!q.with().empty()) return "Views containing WITH are not automatically updatable.";
    if (q.limit() || q.offset()) return "Views containing LIMIT or OFFSET are not automatically updatable.";
    constexpr const char* not_single = "Views that do not select from a single table or view are not automatically updatable.";
    // The relation it reads.
    std::shared_ptr<const Table> rt;
    if (!q.is_values() && q.from().size() == 1 && q.from()[0].kind() == ast::TableRef::K::table) {
        const RangeRef f = q.from()[0];
        out.key = st_.catalog().resolve(f.schema(), f.name());
        if (auto t = st_.catalog().table(out.key); t && !t->matview()) rt = t;
        else if (st_.catalog().view(out.key)) {
            auto vt = view_table(st_, out.key);
            if (vt) rt = *vt;
        }
        out.ref = std::string(f.alias().empty() ? f.name() : f.alias());
        if (f.alias().empty() && rt) out.ref_schema = st_.catalog().schema_name(rt->schema);
    }
    // Its aggregates, window functions, set-returning functions: its items
    // bound over the relation (over none, read from the text).
    std::vector<AggSpec> aggs;
    std::vector<WinSpec> wins;
    std::vector<SrfCall> srfs;
    bool grouping = false;
    if (rt) {
        Scope ls;
        ls.aggs = &aggs;
        ls.wins = &wins;
        ls.srfs = &srfs;
        ls.has_grouping = &grouping;
        ls.named_windows = q.windows();
        Rel r;
        r.alias = out.ref;
        r.schema = out.ref_schema;
        for (const auto& c: rt->cols) {
            r.cols.push_back(c.name);
            r.types.push_back(c.type);
        }
        r.hidden.assign(r.cols.size(), false);
        ls.width = int(r.cols.size());
        ls.rels.push_back(std::move(r));
        for (const ItemRef it: q.items()) {
            if (it.expr()) (void)expr(it.expr(), ls);
        }
    }
    else {
        auto walk = [&](auto& self, ExprRef e) -> void {
            if (e.over()) wins.emplace_back();
            else if (e.kind() == EK::func && sql_agg_of(e.op())) aggs.emplace_back();
            for (const auto& a: e.args()) {
                if (a) self(self, a);
            }
            if (e.else_()) self(self, e.else_());
        };
        for (const ItemRef it: q.items()) {
            if (it.expr()) walk(walk, it.expr());
        }
    }
    if (!aggs.empty()) return "Views that return aggregate functions are not automatically updatable.";
    if (!wins.empty()) return "Views that return window functions are not automatically updatable.";
    if (!srfs.empty()) return "Views that return set-returning functions are not automatically updatable.";
    if (!rt) return not_single;
    // Its columns: a bare column of the relation each, or why not.
    // (A view being made, CREATE VIEW's: its names from its text.)
    auto shape = st_.catalog().view(rel_key(v.schema, v.name)) == &v ? view_table(st_, rel_key(v.schema, v.name)) : Expected<std::shared_ptr<Table>>{};
    bool any = false;
    auto add = [&](std::string name, int src, const char* why) {
        const size_t k = out.cols.size();
        if (shape && *shape && k < (*shape)->cols.size()) name = (*shape)->cols[k].name;
        else if (k < v.cols.size()) name = v.cols[k];
        out.cols.push_back(std::move(name));
        out.src.push_back(src);
        out.why.push_back(src >= 0 ? nullptr : why);
        any = any || src >= 0;
    };
    const auto items = q.items();
    for (size_t i = 0; i < items.size(); i++) {
        const ExprRef e = items[i].expr();
        if (!e) {   // '*' (a view's text keeps it): the relation's columns
            for (size_t c = 0; c < rt->cols.size(); c++) add(rt->cols[c].name, int(c), nullptr);
            continue;
        }
        std::string name = !items[i].alias().empty() ? std::string(items[i].alias()) : e.kind() == EK::column ? std::string(e.text()) : std::string("?column?");
        int src = -1;
        const char* why = "View columns that are not columns of their base relation are not updatable.";
        if (e && e.kind() == EK::column) {
            const std::string_view qual = e.qual(), text = e.text();
            const bool ours = qual.empty() || qual == out.ref || (!out.ref_schema.empty() && qual == out.ref_schema + "." + out.ref);
            if (ours) {
                if (const int c = rt->find(std::string(text)); c >= 0) src = c;
                else if (text == "ctid" || text == "xmin" || text == "xmax" || text == "cmin" || text == "cmax" || text == "tableoid") {
                    why = "View columns that refer to system columns are not updatable.";
                }
                else if (qual.empty() && text == out.ref) {
                    why = "View columns that return whole-row references are not updatable.";
                }
            }
        }
        add(std::move(name), src, why);
    }
    if (check_cols && !any) return "Views that have no updatable columns are not automatically updatable.";
    return nullptr;
}
namespace binder_impl {

Unexpected view_not_updatable_error(const View& v, char cmd, const char* why)
{
    switch (cmd) {
        case 'i':
            return sql_error_detail_hint("55000", std::format("cannot insert into view \"{}\"", v.name), why,
                                         "To enable inserting into the view, provide an INSTEAD OF INSERT trigger or an unconditional ON INSERT DO INSTEAD rule.");
        case 'u':
            return sql_error_detail_hint("55000", std::format("cannot update view \"{}\"", v.name), why,
                                         "To enable updating the view, provide an INSTEAD OF UPDATE trigger or an unconditional ON UPDATE DO INSTEAD rule.");
        default:
            return sql_error_detail_hint("55000", std::format("cannot delete from view \"{}\"", v.name), why,
                                         "To enable deleting from the view, provide an INSTEAD OF DELETE trigger or an unconditional ON DELETE DO INSTEAD rule.");
    }
}
}   // namespace binder_impl

const char* view_not_updatable(StoreAccess& st, const View& v, bool check_cols)
{
    TextPool pool;
    std::vector<SqlType> pts;
    Binder b(st, pool, pts);
    ViewLevel lv;
    return b.view_level(v, check_cols, lv);
}
namespace binder_impl {

int updatable_events(StoreAccess& st, std::string_view key, bool include_triggers, const std::vector<int>* cols, int depth)
{
    constexpr int all = 8 | 4 | 16;
    if (auto t = st.catalog().table(key)) return t->matview() ? 0 : all;
    const View* v = st.catalog().view(key);
    if (!v || depth > 100) return 0;
    int events = 0;
    if (include_triggers) {
        for (const auto& tr: v->triggers) {
            if (tr.timing != 'i') continue;
            if (tr.events & TrigInsert) events |= 8;
            if (tr.events & TrigUpdate) events |= 4;
            if (tr.events & TrigDelete) events |= 16;
        }
        if (events == all) return events;
    }
    TextPool pool;
    std::vector<SqlType> pts;
    Binder b(st, pool, pts);
    ViewLevel lv;
    if (b.view_level(*v, false, lv)) return events;
    std::vector<int> updatable;   // the relation's columns of the view's updatable ones asked
    for (size_t c = 0; c < lv.src.size(); c++) {
        if (lv.src[c] >= 0 && (!cols || std::ranges::find(*cols, int(c)) != cols->end())) updatable.push_back(lv.src[c]);
    }
    int auto_events = updatable.empty() ? 16 : all;   // DELETE needs no column
    if (!st.catalog().table(lv.key)) auto_events &= updatable_events(st, lv.key, include_triggers, &updatable, depth + 1);
    return events | auto_events;
}
}   // namespace binder_impl

int relation_updatable_events(StoreAccess& st, std::string_view key, bool include_triggers, const std::vector<int>* cols)
{
    return updatable_events(st, key, include_triggers, cols, 0);
}


Expected<std::shared_ptr<TargetView>> target_view_of(StoreAccess& st, std::string_view key, char cmd)
{
    const View* v = key.empty() ? nullptr : st.catalog().view(key);
    if (!v) return std::shared_ptr<TargetView>();
    auto tv = std::make_shared<TargetView>();
    tv->cmd = cmd;
    LOGOS_TRY(auto shape, view_table(st, key));
    tv->shape = std::move(shape);
    TextPool pool;
    std::vector<SqlType> pts;
    Binder b(st, pool, pts);
    for (const View* cur = v;;) {
        if (tv->levels.size() > 100) {
            return sql_error("42P17", std::format("infinite recursion detected in rules for relation \"{}\"", cur->name));
        }
        ViewLevel lv;
        if (const char* why = b.view_level(*cur, cmd != 'd', lv)) return view_not_updatable_error(*cur, cmd, why);
        const std::string next = lv.key;
        tv->levels.push_back(std::move(lv));
        if (auto t = st.catalog().table(next)) {
            tv->table = std::move(t);
            break;
        }
        cur = st.catalog().view(next);
        // A view below with INSTEAD OF triggers of the event: they write
        // (PostgreSQL's rewriter stops at it).
        const uint8_t ev = cmd == 'i' ? TrigInsert : cmd == 'u' ? TrigUpdate : TrigDelete;
        if (std::ranges::any_of(cur->triggers, [&](const Trigger& tr) { return tr.timing == 'i' && (tr.events & ev); })) {
            LOGOS_TRY(auto vt, view_table(st, next));
            tv->table = std::move(vt);
            tv->instead = true;
            break;
        }
    }
    for (size_t c = 0; c < tv->levels[0].src.size(); c++) {
        int i = int(c);
        for (const auto& lv: tv->levels) {
            i = lv.src[size_t(i)];
            if (i < 0) break;
        }
        tv->base.push_back(i);
    }
    return tv;
}

Expected<std::vector<int>> TargetView::written(const std::vector<int>& cols) const
{
    std::vector<int> req = cols;
    for (const auto& lv: levels) {
        for (size_t c = 0; c < lv.src.size(); c++) {
            if (lv.src[c] >= 0 || std::ranges::find(req, int(c)) == req.end()) continue;
            return sql_error_detail("0A000",
                                    std::format("cannot {} column \"{}\" of view \"{}\"", cmd == 'i' ? "insert into" : "update", lv.cols[c], lv.view->name),
                                    lv.why[c]);
        }
        for (auto& r: req) r = lv.src[size_t(r)];
    }
    return req;
}

ExprH domain_check_over(const ExprH& check, const std::string& col)
{
    if (!check) {
        // NOT NULL: col IS NOT NULL.
        L2Writer w;
        ast::Expr c;
        c.kind = EK::column;
        c.text = col;
        ast::Expr e;
        e.kind = EK::is;
        e.op = "null";
        e.negated = true;
        e.args = {w.finish(std::move(c))};
        return w.finish(std::move(e));
    }
    return renamed_column(check, "value", col);
}

Expected<std::shared_ptr<Table>> view_table(StoreAccess& st, std::string_view key)
{
    const View* v = st.catalog().view(key);
    if (!v) return std::shared_ptr<Table>();
    TextPool pool;
    std::vector<SqlType> pts;
    Binder b(st, pool, pts);
    LOGOS_TRY(auto plan, b.bind_query(*v->query));
    auto t = std::make_shared<Table>();
    t->name = v->name;
    t->schema = v->schema;
    t->oid = v->oid;
    t->triggers = v->triggers;
    for (size_t i = 0; i < plan->types.size(); i++) {
        Column c;
        c.name = i < v->cols.size() ? v->cols[i] : plan->names[i];
        c.type = plan->types[i].id == TypeId::unknown ? SqlType{TypeId::text} : plan->types[i];
        t->cols.push_back(std::move(c));
    }
    number_columns(*t);
    return t;
}

}   // namespace memoria::sql

