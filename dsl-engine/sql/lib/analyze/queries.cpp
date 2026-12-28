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
#include <numeric>

namespace memoria::sql {

namespace binder_impl {

// Grouped: group expressions to their slots, aggregates after them. `at`: the nodes' places in the
// statement, if they are kept (Binder::origin_pos); a node made of another is where that one is.
Expected<SExpr> regroup(const SExpr& e, const std::vector<SExpr>& groups, int ngroups, int gid, std::unordered_map<const void*, uint32_t>* at)
{
    if (!e) return e;
    if (e->get_kind() == BK::call && e->get_fn() == Fn::grouping) {
        // GROUPING(a, ...): a bit per argument, set when the row's grouping set
        // lacks it (PostgreSQL's); 0 for a plain GROUP BY.
        auto r = mk(BK::call, SqlType{TypeId::int4});
        r->set_fn(Fn::grouping_bits);
        std::vector<SExpr> bits{gid >= 0 ? colref(gid, SqlType{TypeId::int8}) : constant(Value::of_int(TypeId::int8, 0), SqlType{TypeId::int8})};
        for (size_t i = 0; i < e->get_args().size(); i++) {
            const auto& a = e->get_args()[i];
            int found = -1;
            for (size_t g = 0; g < groups.size() && found < 0; g++) {
                if (same_node(*groups[g], *a)) found = int(g);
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
        if (same_node(*groups[g], *e)) {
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
    std::vector<SExpr> args = c->get_args();
    for (size_t i = 0; i < row_args(*c); i++) {
        LOGOS_TRY(args[i], regroup(args[i], groups, ngroups, gid, at));
    }
    if (!args.empty()) c->set_args(std::move(args));
    LOGOS_TRY(auto lhs, regroup(c->get_lhs(), groups, ngroups, gid, at));
    c->set_lhs(std::move(lhs));
    if (!c->get_items().empty()) {
        std::vector<SExpr> items = c->get_items();
        for (auto& a: items) {
            LOGOS_TRY(a, regroup(a, groups, ngroups, gid, at));
        }
        c->set_items(std::move(items));
    }
    LOGOS_TRY(auto otherwise, regroup(c->get_else(), groups, ngroups, gid, at));
    c->set_else(std::move(otherwise));
    set_key(*c);
    if (at) {
        if (const auto of = at->find(node_id(e)); of != at->end()) {
            const uint32_t place = of->second;
            at->try_emplace(node_id(c), place);
        }
    }
    return c;
}

// A set-returning function's call replaced by its column of the project_set node.
SExpr resrf(const SExpr& e, int base)
{
    if (!e) return e;
    if (e->get_kind() == BK::srf) {
        return colref(base + e->get_index(), e->get_type(), std::string(e->get_name()));
    }
    auto c = clone(e);
    auto each = [&](const std::vector<SExpr>& xs) {
        std::vector<SExpr> r;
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

bool has_srf(const SExpr& e)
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
Expected<void> srf_in_lazy(const SExpr& e)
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

Expected<void> check_srfs(const std::vector<SExpr>& items, const std::vector<SAgg>& aggs, const std::vector<SWin>& wins,
                          const std::vector<SSrf>& srfs)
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
SExpr rewin(const SExpr& e, int base)
{
    if (!e) return e;
    if (e->get_kind() == BK::window) {
        return colref(base + e->get_index(), e->get_type(), std::string(e->get_name()));
    }
    auto c = clone(e);
    auto each = [&](const std::vector<SExpr>& xs) {
        std::vector<SExpr> r;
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

namespace {

// A FROM item's column (a target view's: what it is over its table's row).
SExpr column_of(const Rel& rel, size_t c)
{
    rel.mark(c);
    return rel.exprs.empty() ? colref(rel.offset + int(c), rel.types[c], rel.alias + "." + rel.cols[c]) : rel.exprs[c];
}

}

Expected<bool> Binder::star_items(ItemRef it, Scope& s, std::vector<SExpr>& items, std::vector<std::string>& names)
{
    // Its columns anew: a WITH query named twice is bound twice.
    const bool several = it.star() || (it.expr().kind() == EK::field && it.expr().star());
    if (resolutions && several) [[unlikely]] resolutions->stars[it.id()].clear();
    bool star = it.star();
    std::string_view qual = star ? std::string_view(it.star_qual()) : std::string_view();
    if (!star && several && names_row(it.expr().args()[0], s)) {
        // (t).* of a FROM item's whole row: t.* (PostgreSQL's ExpandRowReference).
        const ExprRef row = it.expr().args()[0];
        const auto rel = std::ranges::find_if(s.rels, [&](const Rel& r) { return qual_matches(r, row.text()); });
        if (rel != s.rels.end()) {
            star = true;
            qual = row.text();
            resolved(row.id(), Resolution{.kind = Resolution::K::column, .level = s.query, .range = rel->ref});
        }
    }
    if (star) {
        bool any = false;
        // '*': the FROM's columns, USING's first and once; t.*: t's own,
        // in its order, a USING column too (PostgreSQL's). (What run_merge adds
        // to its join's rows is not t's.)
        std::vector<std::pair<int, int>> own;
        if (!qual.empty()) {
            for (size_t r = 0; r < s.rels.size(); r++) {
                if (!qual_matches(s.rels[r], qual)) continue;
                for (size_t c = 0; c < s.rels[r].cols.size(); c++) {
                    if (!s.rels[r].cols[c].starts_with('\x01')) own.emplace_back(int(r), int(c));
                }
            }
        }
        for (auto [r, c]: qual.empty() ? s.star : own) {
            const auto& rel = s.rels[size_t(r)];
            items.push_back(column_of(rel, size_t(c)));
            names.push_back(rel.cols[size_t(c)]);
            if (resolutions) [[unlikely]] resolutions->stars[it.id()].push_back(Resolution{.kind = Resolution::K::column, .col = c, .level = s.query, .range = rel.ref});   // M3 Q1
            any = true;
        }
        if (!qual.empty() && !any) {
            bool known = false;
            for (const auto& rel: s.rels) known |= qual_matches(rel, qual);
            if (!known) {
                return it.pos() && !view_depth_ ? Unexpected(with_position(std::move(missing_rte(qual, s).error()), uint32_t(it.pos())))
                                                : missing_rte(qual, s);
            }
        }
        if (qual.empty() && s.rels.empty()) {
            return sql_error("42601", "SELECT * with no tables specified is not valid");
        }
        return true;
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
            if (resolutions) [[unlikely]] resolutions->stars[it.id()].push_back(Resolution{.kind = Resolution::K::output, .col = int(i)});   // M3 Q2
        }
        return true;
    }
    return false;
}

Expected<RExpr> Binder::select(QueryRef q, Scope* parent, std::vector<SExpr>* corr)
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
    std::vector<SAgg> aggs;
    s.aggs = &aggs;
    s.no_aggs = "WHERE";
    bool grouping_used = false;
    s.has_grouping = &grouping_used;
    std::vector<SWin> wins;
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
    std::vector<SSrf> srfs;
    s.srfs = &srfs;
    std::vector<SExpr> items;
    std::vector<std::string> names;
    std::vector<ExprRef> item_ast;
    for (const auto& it: q.items()) {
        LOGOS_TRY(const bool star, star_items(it, s, items, names));
        if (star) {
            item_ast.resize(items.size());
            continue;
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
    std::vector<SExpr> groups;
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
    SExpr having;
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
        SExpr e;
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
                    else if (!same_node(*items[i], *items[size_t(found)])) count++;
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
    std::vector<SExpr> don;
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

    // F67: a table's columns depend on its primary key. With all of the key's
    // columns in a plain GROUP BY, the table's other columns are grouped by too
    // (the groups are the same), so the select list and HAVING may read them,
    // as PostgreSQL's check_functional_grouping allows. Only those the query reads,
    // now that all of its expressions are bound (G7b2: no other is asked of the role).
    if (!groups.empty() && !q.has_grouping_sets()) {
        auto grouped_by = [&](int slot) {
            return std::ranges::any_of(groups, [&](const SExpr& g) { return g->get_kind() == BK::column && g->get_index() == slot; });
        };
        for (const auto& rel: s.rels) {
            if (rel.pk.empty()) continue;
            if (!std::ranges::all_of(rel.pk, [&](int c) { return grouped_by(rel.offset + c); })) continue;
            for (size_t c = 0; c < rel.cols.size(); c++) {
                const int slot = rel.offset + int(c);
                if (rel.used && c < rel.used->size() && !(*rel.used)[c]) continue;
                // A column of a type without equality (json) stays out: read, it is the error it was.
                if (!grouped_by(slot) && needs_equality(rel.types[c])) groups.push_back(colref(slot, rel.types[c], rel.cols[c]));
            }
        }
    }

    // Grouping.
    const bool sets = q.has_grouping_sets();
    // Grouping sets: the same expression twice is one group (PostgreSQL's
    // transformGroupClause), so GROUPING SETS ((a, b), (a)) and ROLLUP (a, b) lay out
    // their rows alike (M3 Q2b: a query's text reads back as its tree). `group_of`: a
    // GROUP BY expression's group.
    std::vector<int> group_of(groups.size());
    if (sets) {
        std::vector<SExpr> once;
        for (size_t g = 0; g < groups.size(); g++) {
            group_of[g] = -1;
            for (size_t h = 0; h < once.size() && group_of[g] < 0; h++) {
                if (same_node(*once[h], *groups[g])) group_of[g] = int(h);
            }
            if (group_of[g] < 0) {
                group_of[g] = int(once.size());
                once.push_back(groups[g]);
            }
        }
        groups = std::move(once);
    }
    const bool grouped = !groups.empty() || !aggs.empty() || sets || having;   // HAVING alone: one group of all rows
    if (grouped) {
        for (const auto& g: groups) {
            LOGOS_TRY_VOID(needs_equality(g->get_type()));
        }
        const int ng = int(groups.size());
        int gid = -1;
        if (!sets) {
            plan = make::aggregate(plan, groups, aggs);
        }
        else {
            // ROLLUP, CUBE, GROUPING SETS (V6): an aggregate per set, its rows laid out
            // as [the groups (a set's absent ones NULL), the set's gid, the aggregates],
            // all of them appended. gid has the bit g of each group g the set lacks.
            const auto gsets = q.grouping_sets();
            if (gsets.size() > 4096) return sql_error("54001", "too many grouping sets present (maximum 4096)");
            if (ng > 62) return sql_error("54000", "too many grouping columns in grouping sets");
            RExpr all;
            for (const auto& set: gsets) {
                std::vector<bool> in(groups.size());
                for (int g: set) in[size_t(group_of[size_t(g)])] = true;
                std::vector<SExpr> ks;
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
                const int nks = int(ks.size());
                auto a = make::aggregate(plan, std::move(ks), aggs);
                std::vector<SExpr> cols;
                std::vector<std::string> names;
                for (size_t g = 0; g < groups.size(); g++) {
                    const int src = at[g];
                    cols.push_back(src >= 0 ? colref(src, groups[g]->get_type()) : constant(Value::null_of(groups[g]->get_type().id), groups[g]->get_type()));
                    names.push_back("?group?");
                }
                cols.push_back(constant(Value::of_int(TypeId::int8, bits), SqlType{TypeId::int8}));
                names.push_back("?gid?");
                for (size_t i = 0; i < aggs.size(); i++) {
                    cols.push_back(colref(nks + int(i), aggs[i].type));
                    names.push_back("?agg?");
                }
                auto pr = make::project(a, std::move(cols), std::move(names));
                if (!all) {
                    all = pr;
                    continue;
                }
                all = make::setop(SetOp::union_, true, all, pr, all->get_types());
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
            auto r = regroup(items[i], groups, na, gid, origin_pos);
            if (!r) return Unexpected(placed(std::move(r.error()), i < item_ast.size() ? item_ast[i] : ExprRef()));
            items[i] = std::move(*r);
        }
        if (having) {
            auto r = regroup(having, groups, na, gid, origin_pos);
            if (!r) return Unexpected(placed(std::move(r.error()), q.having()));
            having = std::move(*r);
        }
        for (auto& k: keys) {
            if (k.e) {
                LOGOS_TRY(k.e, regroup(k.e, groups, na, gid, origin_pos));
            }
        }
        for (auto& d: don) {
            LOGOS_TRY(d, regroup(d, groups, na, gid, origin_pos));
        }
        for (auto& w: wins) {
            for (auto* v: {&w.args, &w.partition, &w.order}) {
                for (auto& x: *v) {
                    LOGOS_TRY(x, regroup(x, groups, na, gid, origin_pos));
                }
            }
            for (auto* x: {&w.agg.arg, &w.agg.arg2, &w.agg.filter}) {
                LOGOS_TRY(*x, regroup(*x, groups, na, gid, origin_pos));
            }
        }
        for (auto& c: srfs) {
            for (auto& x: c.args) {
                LOGOS_TRY(x, regroup(x, groups, na, gid, origin_pos));
            }
        }
        if (having) {
            plan = make::filter(plan, having);
        }
    }
    else if (grouping_used) {
        return sql_error_at("42803", "arguments to GROUPING must be grouping expressions of the associated query level",
                            s.grouping_pos.value_or(0));
    }

    // Window functions: a column each after the input's (6.5).
    if (!wins.empty()) {
        const int base = int(plan->get_types().size());
        plan = make::window(std::move(plan), std::move(wins), "?window?");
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
        const int base = int(plan->get_types().size());
        std::vector<std::string> srf_names(srfs.size(), "?srf?");
        plan = make::project_set(std::move(plan), std::move(srfs), std::move(srf_names));
        for (auto& it: items) it = resrf(it, base);
    }

    // An output column per ORDER BY expression that is not one.
    const size_t visible = items.size();
    std::vector<SExpr> all = items;
    std::vector<std::string> all_names = names;
    for (auto& k: keys) {
        if (k.col >= 0) continue;
        for (size_t i = 0; i < visible; i++) {
            if (same_node(*items[i], *k.e)) {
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
            if (same_node(*all[i], *d)) {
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

    plan = make::project(plan, all, all_names);

    auto sort_node = [&](RExpr in) {
        std::vector<make::SortKey> ks;
        for (const auto& k: keys) ks.push_back({k.col, k.desc, k.nulls_first});
        return make::sort(std::move(in), ks);
    };

    for (const auto& k: keys) {
        LOGOS_TRY_VOID(needs_order(plan->get_types()[size_t(k.col)]));
    }
    if (q.distinct() && don.empty()) {
        for (const auto& t: plan->get_types()) {
            LOGOS_TRY_VOID(needs_equality(t));
        }
        plan = make::distinct(std::move(plan));
        if (!keys.empty()) plan = sort_node(plan);
    }
    else if (!don.empty()) {
        if (!keys.empty()) plan = sort_node(plan);
        for (int c: don_cols) {
            LOGOS_TRY_VOID(needs_equality(plan->get_types()[size_t(c)]));
        }
        plan = make::distinct(std::move(plan), don_cols);
    }
    else if (!keys.empty()) {
        plan = sort_node(plan);
    }

    if (q.limit() || q.offset()) {
        std::vector<SExpr> ties;
        if (q.with_ties()) {
            if (keys.empty()) return sql_error("42601", "WITH TIES cannot be specified without ORDER BY clause");
            for (const auto& k: keys) ties.push_back(colref(k.col, plan->get_types()[size_t(k.col)]));
        }
        SExpr count, skip;
        s.aggs = nullptr;
        s.wins = nullptr;
        if (q.limit()) { LOGOS_TRY(count, row_count(q.limit(), s, "LIMIT")); }
        if (q.offset()) { LOGOS_TRY(skip, row_count(q.offset(), s, "OFFSET")); }
        plan = make::limit(std::move(plan), std::move(count), std::move(skip), q.with_ties(), std::move(ties));
    }

    if (all.size() != visible) {
        std::vector<SExpr> cols;
        for (size_t i = 0; i < visible; i++) cols.push_back(colref(int(i), plan->get_types()[i]));
        plan = make::project(plan, cols, names);
    }
    if (any_origin) plan->set_origins(std::move(origins));
    return plan;
}

Expected<SExpr> Binder::row_count(ExprRef e, Scope& s, const char* clause)
{
    s.no_aggs = clause;
    LOGOS_TRY(auto n, expr(e, s));
    if (reads_own_column(*n)) return sql_error_at("42P10", std::format("argument of {} must not contain variables", clause), leftmost_pos(e));
    return coerce(n, SqlType{TypeId::int8});
}

// G15: whether a query's column has an explicit collation (a COLLATE in its
// select list, PostgreSQL's target entry's derivation).
bool coll_explicit_of(RExpr p, size_t i)
{
    for (int depth = 0; p && depth < 64; depth++) {
        if (!p->get_coll_explicit().empty()) return i < p->get_coll_explicit().size() && p->get_coll_explicit()[i];
        if (p->get_kind() == PK::setop) return false;
        if (p->get_kind() == PK::project) {
            if (i >= p->get_exprs().size()) return false;
            const SExpr e = p->get_exprs()[i];
            if (e->get_coll_how() == CollExplicit) return true;
            if (e->get_kind() != BK::column || e->get_index() < 0) return false;
            i = size_t(e->get_index());
            p = RExpr(p->get_in());
            continue;
        }
        if (!p->get_in() || p->get_in()->get_types().size() < p->get_types().size()) return false;
        p = RExpr(p->get_in());   // sort, limit, distinct, filter: the same columns
    }
    return false;
}

Expected<RExpr> Binder::set_query(QueryRef q, Scope* parent, std::vector<SExpr>* corr)
{
    locks_.next = locks_.level;
    LOGOS_TRY(auto l, query(q.left(), parent, corr));
    locks_.next = locks_.level;
    LOGOS_TRY(auto r, query(q.right(), parent, corr));
    const char* opname = q.op() == SetOp::union_ ? "UNION" : q.op() == SetOp::intersect ? "INTERSECT" : "EXCEPT";
    if (l->get_types().size() != r->get_types().size()) {
        return sql_error("42601", std::format("each {} query must have the same number of columns", opname));
    }
    std::vector<SqlType> types;
    std::vector<bool> explicit_cols;
    bool cast_l = false, cast_r = false;
    for (size_t i = 0; i < l->get_types().size(); i++) {
        auto t = result_common_type(l->get_types()[i], r->get_types()[i]);
        if (!t) {
            return sql_error("42804", std::format("{} types {} and {} cannot be matched", opname, tname(l->get_types()[i]),
                                                  tname(r->get_types()[i])));
        }
        // An array's elements' type kept; H-R9: an unknown side takes the
        // other's mod (a range's or multirange's type is its mod: it was lost,
        // '[1,1]' not made canonical).
        // (A typmod is kept only when both sides have it: varchar(3) beside ''
        // is varchar.)
        const bool rng = t->id == TypeId::range || t->id == TypeId::multirange;
        const int32_t mod = l->get_types()[i] == r->get_types()[i] ? l->get_types()[i].mod
                          : rng && l->get_types()[i].id == TypeId::unknown ? r->get_types()[i].mod
                          : rng && r->get_types()[i].id == TypeId::unknown ? l->get_types()[i].mod : -1;
        SqlType ct{t->id, mod, t->elem};
        if (collatable(ct)) {
            // G15: the columns' collations, both implicit (select_common_collation;
            // UNION ALL takes a conflict, the others fail).
            CollState st;
            for (const RExpr& sp: {l, r}) {
                const auto& side = sp->get_types()[i];
                if (!collatable(side)) continue;
                const uint8_t how = coll_explicit_of(sp, i) ? uint8_t(CollExplicit) : uint8_t(CollImplicit);
                coll_merge(st, {side.coll == CollIndeterminate ? uint16_t(0) : side.coll, how, 0, 0, 0});
            }
            if (st.how == CollClash) {
                auto err = sql_error("42P21", std::format("collation mismatch between explicit collations \"{}\" and \"{}\"",
                                                          collation_desc(st.coll).name, collation_desc(st.coll2).name));
                // H-R10: at the right side's COLLATE (PostgreSQL's location of its column).
                if (r->get_kind() == PK::project && i < r->get_exprs().size() && r->get_exprs()[i]->get_coll_how() == CollExplicit && r->get_exprs()[i]->get_coll_pos()
                    && !view_depth_) {
                    return Unexpected(with_position(std::move(err.error()), uint32_t(r->get_exprs()[i]->get_coll_pos())));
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
                    : st.how == CollConflict || l->get_types()[i].coll == CollIndeterminate || r->get_types()[i].coll == CollIndeterminate
                    ? CollIndeterminate : st.coll;
        }
        types.push_back(ct);
        cast_l |= l->get_types()[i] != ct;
        cast_r |= r->get_types()[i] != ct;
    }
    auto conform = [&](RExpr p) -> Expected<RExpr> {
        std::vector<SExpr> cols;
        for (size_t i = 0; i < types.size(); i++) {
            LOGOS_TRY(auto c, coerce(colref(int(i), p->get_types()[i]), types[i]));
            cols.push_back(c);
        }
        return make::project(p, cols, p->get_names());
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
    if (std::ranges::contains(explicit_cols, true)) explicit_cols.resize(types.size());
    else explicit_cols.clear();
    return make::setop(q.op(), q.all(), l, r, std::move(types), std::move(explicit_cols));
}

Expected<RExpr> Binder::query(QueryRef q, Scope* parent, std::vector<SExpr>* corr)
{
    // A query nests through CTEs and FROM items with large frames between
    // the expressions' checks (Q-R31: a chain of 2100 CTEs overflowed).
    if (stack_too_deep()) [[unlikely]] return stack_depth_error();
    // S20: the query's own locks, or it is locked whole by the one it is in.
    struct LocksGuard {
        Locks& v;
        Locks saved;
        ~LocksGuard() { v = saved; }
    } locks_guard{locks_, locks_};
    locks_ = Locks{.level = std::exchange(locks_guard.saved.next, false)};
    std::vector<LockedRange> locked;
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
        d->pos = c.pos();
        d->cols = c.cols().strings();
        d->q = c.query();
        d->recursive = q.recursive();
        d->parent = parent;
        d->corr = corr;
        d->env = cte_env_;
        cte_env_.push_back(d.get());
        defs.push_back(std::move(d));
    }
    auto r = [&]() -> Expected<RExpr> {
        if (q.locking()) [[unlikely]] {
            LOGOS_TRY_VOID(locked_ranges(q, locked));
            if (q.op() != SetOp::none) locks_.level = true;   // both its sides
            locks_.ranges = &locked;
            if (resolutions) resolutions->locked[q.id()] = locked;
        }
        if (q.modify()) return modify(q, parent, corr);
        if (q.op() != SetOp::none) {
            LOGOS_TRY(auto p, set_query(q, parent, corr));
            // ORDER BY and LIMIT of a set operation: its output columns.
            if (!q.order().empty()) {
                std::vector<make::SortKey> ks;
                for (const auto& o: q.order()) {
                    int col = -1;
                    LOGOS_TRY_VOID(no_other_constant(o.expr(), "ORDER BY"));
                    if (is_int_literal(o.expr())) {
                        const long n = std::strtol(std::string(o.expr().text()).c_str(), nullptr, 10);
                        if (n < 1 || size_t(n) > p->get_types().size()) {
                            return sql_error("42P10", std::format("ORDER BY position {} is not in select list", n));
                        }
                        col = int(n - 1);
                    }
                    else if (o.expr().kind() == EK::column && o.expr().qual().empty()) {
                        for (size_t i = 0; i < p->get_names().size(); i++) {
                            if (p->get_names()[i] == o.expr().text()) {
                                col = int(i);
                                resolved(o.expr().id(), Resolution{.kind = Resolution::K::output, .col = col, .level = q.id()});   // M3 Q1
                                break;
                            }
                        }
                    }
                    if (col < 0) {
                        return sql_error("0A000", "invalid UNION/INTERSECT/EXCEPT ORDER BY clause");
                    }
                    LOGOS_TRY_VOID(key_collation_ok(*colref(col, p->get_types()[size_t(col)]), 0));   // G15
                    ks.push_back({col, o.desc(), o.nulls() == 0 ? o.desc() : o.nulls() == 1});
                }
                p = make::sort(std::move(p), ks);
            }
            if (q.limit() || q.offset()) {
                std::vector<SExpr> ties;
                if (q.with_ties()) {
                    if (q.order().empty()) return sql_error("42601", "WITH TIES cannot be specified without ORDER BY clause");
                    ties = p->get_exprs();   // the sort's: its columns
                }
                Scope around;
                around.parent = parent;
                around.corr = corr;
                around.query = q.id();
                SExpr count, skip;
                if (q.limit()) { LOGOS_TRY(count, row_count(q.limit(), around, "LIMIT")); }
                if (q.offset()) { LOGOS_TRY(skip, row_count(q.offset(), around, "OFFSET")); }
                p = make::limit(std::move(p), std::move(count), std::move(skip), q.with_ties(), std::move(ties));
            }
            return p;
        }
        if (q.is_values()) {
            const size_t width = q.values()[0].size();
            std::vector<std::vector<SExpr>> rows;
            Scope s;
            s.parent = parent;
            s.corr = corr;
            s.query = q.id();
            s.no_aggs = "VALUES";
            for (const auto& row: q.values()) {
                if (row.size() != width) {
                    return sql_error("42601", "VALUES lists must all be the same length");
                }
                std::vector<SExpr> r;
                for (const auto& e: row) {
                    LOGOS_TRY(auto b, expr(e, s));
                    r.push_back(b);
                }
                rows.push_back(std::move(r));
            }
            std::vector<SqlType> types;
            std::vector<std::string> names;
            std::vector<bool> explicit_cols;
            for (size_t c = 0; c < width; c++) {
                std::vector<SExpr> col;
                for (auto& r: rows) col.push_back(r[c]);
                LOGOS_TRY(col, unify(std::move(col), "VALUES"));
                for (size_t i = 0; i < rows.size(); i++) rows[i][c] = col[i];
                SqlType ct = united_type(col);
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
                        explicit_cols.resize(width);
                        explicit_cols[c] = true;
                    }
                }
                types.push_back(ct);
                names.push_back(std::format("column{}", c + 1));
            }
            if (!q.order().empty() || q.limit() || q.offset()) {
                return sql_error("0A000", "ORDER BY and LIMIT of VALUES are not supported");
            }
            return make::values(std::move(rows), std::move(types), std::move(names), std::move(explicit_cols));
        }
        return select(q, parent, corr);
    }();
    // (A view's, when it is read: they bound at its CREATE.)
    if (view_depth_ == 0 || resolutions) {
        for (const auto& d: defs | std::views::reverse) {   // (one that another unread one reads: with it)
            if (!r || d->read) continue;
            if (auto x = cte_unread(*d); !x) r = Unexpected(std::move(x.error()));
        }
    }
    cte_env_.resize(env_size);
    if (resolutions && r) [[unlikely]] resolutions->outputs[q.id()] = (*r)->get_names();   // M3 Q2
    return r;
}

Expected<RExpr> Binder::bind_query(QueryRef q)
{
    if (check_resolutions.load(std::memory_order_relaxed)) [[unlikely]] return bind_query_checked(q);
    const auto in = doc_.scope(st_);
    return query(q, nullptr, nullptr);
}

SExpr Binder::row_slot(int i, const SqlType& t)
{
    const auto in = doc_.scope(st_);
    return colref(i, t);
}

SExpr Binder::value_of(const Value& v, const SqlType& t)
{
    const auto in = doc_.scope(st_);
    return constant(v, t);
}

// M3 Q1's law (tests): the query bound with a record (the caller's, a CREATE VIEW's,
// else one of its own), then each name it resolved found in the record.
Expected<RExpr> Binder::bind_query_checked(QueryRef q)
{
    Resolutions own;
    Resolutions* const callers = resolutions;
    Resolutions& rec = callers ? *callers : own;
    resolutions = &rec;
    const auto in = doc_.scope(st_);
    auto bound = query(q, nullptr, nullptr);
    resolutions = callers;
    LOGOS_TRY(auto r, std::move(bound));
    if (auto m = resolutions_missing(q, rec, [&](const std::string& n) { return user_named(n); }); !m.empty()) {
        return sql_error("XX000", std::format("M3 Q1: the binder's record misses {}", m));
    }
    if (resolutions_seen) resolutions_seen(q, rec, st_.catalog().cat());
    LOGOS_TRY_VOID(query_round_trip(q, rec, r));
    return r;
}

Expected<SExpr> Binder::array_assignment(SExpr a, SExpr v, std::span<const ExprRef> subs, const std::string& col, Scope& s)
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
    std::vector<SExpr> args{a, v};
    auto bound = [&](ExprRef x) -> Expected<SExpr> {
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

Expected<SExpr> Binder::bind_array_assignment(SqlType type, SExpr v, Exprs subs, const std::string& col,
                                              SExpr base)
{
    const auto in = doc_.scope(st_);
    Scope s;
    s.no_aggs = "VALUES";
    // H-R8: t(a[1], a[2]): the earlier item's array the later's base.
    if (!base) base = constant(Value::null_of(type.id), type);
    const std::vector<ExprRef> refs(subs.begin(), subs.end());
    return array_assignment(std::move(base), std::move(v), refs, col, s);
}

// G12: generate_subscripts(a, d[, reverse]) as generate_series(lower, upper)
// (reverse, a constant: (upper, lower, -1)); false: not its arguments.
Expected<bool> Binder::subscripts_as_series(std::vector<SExpr>& args)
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

Expected<SExpr> Binder::bind_scalar(ExprRef e, const char* what)
{
    const auto in = doc_.scope(st_);
    Scope s;
    s.no_aggs = what;
    return expr(e, s);
}

Expected<SExpr> Binder::bind_over_tables(ExprRef e, const Table& t, const std::string& alias, const std::string& alias2)
{
    const auto in = doc_.scope(st_);
    Scope s;
    s.no_aggs = "ON CONFLICT DO UPDATE";
    const int n = int((target_view ? *target_view->table : t).cols.size());
    // G7b2: `excluded`'s columns too (PostgreSQL's)
    LOGOS_TRY_VOID(push_target(s, t, alias, 0, target_read));
    LOGOS_TRY_VOID(push_target(s, t, alias2, n, target_read));
    s.width = 2 * n;
    return expr(e, s);
}

// ---- a statement's own expressions over its target

Expected<void> Binder::target_scope(Scope& s, const Table& t, const std::string& alias)
{
    LOGOS_TRY_VOID(push_target(s, t, alias, 0, target_read));   // G7b2: the target's columns read
    for (size_t c = 0; c < s.rels[0].cols.size(); c++) s.star.emplace_back(0, int(c));
    if (target_join_) {
        s.rels.insert(s.rels.end(), target_join_->rels.begin() + 1, target_join_->rels.end());
        for (const auto x: target_join_->star) {
            if (x.first > 0) s.star.push_back(x);
        }
        s.width = target_join_->width;
    }
    if (returning_extra) {
        Rel x;
        x.alias = returning_extra->alias;
        x.schema = returning_extra->schema;
        x.cols = returning_extra->cols;
        x.types = returning_extra->types;
        x.hidden.assign(x.cols.size(), false);
        x.offset = s.width;
        s.width += int(x.cols.size());
        for (size_t c = 0; c < x.cols.size(); c++) s.star.emplace_back(int(s.rels.size()), int(c));
        s.rels.push_back(std::move(x));
    }
    return {};
}

Expected<SExpr> Binder::set_base(ExprRef e, Scope& s)
{
    if (e.kind() != EK::column || s.rels.size() < 2) return expr(e, s);
    std::vector<Rel> others(std::make_move_iterator(s.rels.begin() + 1), std::make_move_iterator(s.rels.end()));
    s.rels.resize(1);
    auto r = expr(e, s);
    s.rels.insert(s.rels.end(), std::make_move_iterator(others.begin()), std::make_move_iterator(others.end()));
    return r;
}

Expected<SExpr> Binder::bind_set(ExprRef e, const Table& t, const std::string& alias)
{
    const auto in = doc_.scope(st_);
    Scope s;
    s.no_aggs = "UPDATE";
    LOGOS_TRY_VOID(target_scope(s, t, alias));
    LOGOS_TRY(auto r, expr(e, s));
    if (target_join_) slots_of(*r, target_join_->read);
    return r;
}

Expected<Binder::Returning> Binder::bind_returning(Items items, const Table& t, const std::string& alias)
{
    const auto in = doc_.scope(st_);
    Scope s;
    s.no_aggs = "RETURNING";
    LOGOS_TRY_VOID(target_scope(s, t, alias));
    Returning r;
    for (const ItemRef it: items) {
        LOGOS_TRY(const bool star, star_items(it, s, r.exprs, r.names));
        if (star) continue;
        LOGOS_TRY(auto e, expr(it.expr(), s));
        r.names.push_back(it.alias().empty() ? col_name(*e, it.expr()) : std::string(it.alias()));
        r.exprs.push_back(std::move(e));
    }
    for (auto& e: r.exprs) {
        if (e->get_type().id == TypeId::unknown) { LOGOS_TRY(e, coerce(e, SqlType{TypeId::text})); }
        r.types.push_back(e->get_type());
        if (target_join_) slots_of(*e, target_join_->read);
    }
    return r;
}

Expected<void> Binder::join_target(QueryRef j)
{
    const auto in = doc_.scope(st_);
    auto x = std::make_shared<TargetJoin>();
    Scope s;
    s.query = j.id();
    LOGOS_TRY(x->plan, from_clause(j, s, x.get()));
    x->rels = std::move(s.rels);
    x->star = std::move(s.star);
    x->width = s.width;
    const Rel& own = x->rels[0];
    if (own.used) x->where_read = *own.used;
    else x->where_read.assign(own.cols.size(), 1);
    target_join_ = std::move(x);
    return {};
}

SExpr Binder::target_conditions()
{
    const auto in = doc_.scope(st_);
    const int n = int(target_join_->rels[0].cols.size());
    std::vector<SExpr> own;
    for (const auto& c: target_join_->conjuncts) {
        std::vector<int> slots;
        slots_of(*c, slots);
        if (steady_in<SExpr>(c) && std::ranges::all_of(slots, [&](int i) { return i < n; })) own.push_back(c);
    }
    return and_all(own);
}

const std::vector<uint8_t>& Binder::target_where_read() const { return target_join_->where_read; }

RExpr Binder::target_join_rows(std::span<const int> key, std::vector<int>& slots, int& width)
{
    const auto in = doc_.scope(st_);
    auto& x = *target_join_;
    const Rel& own = x.rels[0];
    width = x.width;
    slots.clear();
    for (int i: x.read) {
        if (size_t(i) >= own.cols.size()) slots.push_back(i);
    }
    std::ranges::sort(slots);
    slots.erase(std::ranges::unique(slots).begin(), slots.end());
    std::vector<SExpr> cols;
    for (int c: key) cols.push_back(column_of(own, size_t(c)));
    for (int i: slots) cols.push_back(colref(i, x.plan->get_types()[size_t(i)]));
    if (cols.empty()) cols.push_back(constant(Value::of_bool(true), SqlType{TypeId::boolean}));   // a table of no columns
    std::vector<std::string> names(cols.size());
    return make::project(x.plan, std::move(cols), std::move(names));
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

Expected<SExpr> Binder::domain_checked(SExpr v, const UserType& d, int mode)
{
    const auto in = doc_.scope(st_);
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
    std::vector<SExpr> args{std::move(v)}, names;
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

Expected<SExpr> Binder::bind_field_assignment(SqlType type, SExpr base, NameRefs path, size_t k, SExpr value,
                                              const std::string& col)
{
    const auto in = doc_.scope(st_);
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
    SExpr v;
    if (k + 1 < path.size()) {
        auto sub = call(Fn::record_field, fields[i].type, {base, at});
        LOGOS_TRY(v, bind_field_assignment(fields[i].type, sub, path, k + 1, std::move(value), col));
    }
    else {
        LOGOS_TRY(v, coerce_assign(std::move(value), fields[i].type, fields[i].name));
    }
    return call(Fn::record_set, type, {base, at, v});
}

Expected<void> Binder::literal_domain_check(const SExpr& v, uint64_t domain, bool elements, Pos pos)
{
    if (!v || v->get_kind() != BK::constant) return {};
    auto d = st_.catalog().user_type_by_rid(domain);
    if (!d) return {};
    LOGOS_TRY(auto c, domain_checked(v, *d, elements ? 1 : 0));
    if (auto r = row_engine.value(st_, pool_, c); !r) {
        if (pos && !view_depth_) return Unexpected(with_position(std::move(r.error()), uint32_t(pos)));
        return Unexpected(std::move(r.error()));
    }
    return {};
}

Expected<SExpr> Binder::bind_check_over(ExprRef x, const Table& t)
{
    const auto in = doc_.scope(st_);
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
    if (!x) return false;
    return immutable_in(*x, &st, depth + 1);
}
}   // namespace binder_impl

bool immutable_after_planning(StoreAccess& st, const SExpr& e, int depth)
{
    return immutable_in(e, &st, depth);
}

bool immutable_expr(const SExpr& e) { return immutable_in(e, nullptr, 0); }
namespace binder_impl {

}   // namespace binder_impl

Expected<SExpr> Binder::bind_generated(const Table& t, size_t col, bool validate)
{
    const auto in = doc_.scope(st_);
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
        SExpr user;
        auto find = [&](this auto& self, const SExpr& x) -> void {
            if (!x || user) return;
            if (x->get_kind() == BK::call && x->get_fn() == Fn::user) {
                user = x;
                return;
            }
            for (const auto& a: x->get_args()) self(a);
            self(x->get_lhs());
            self(x->get_else());
            for (const auto& a: x->get_items()) self(a);
        };
        find(e);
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
    if (validate && !immutable_expr(e)) return sql_error("42P17", "generation expression is not immutable");
    return coerce_assign(e, c.type, c.name);
}

Expected<SExpr> Binder::bind_index_part(ExprRef e, const Table& t, bool predicate, bool validate, Pos at)
{
    const auto in = doc_.scope(st_);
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
    if (validate && !immutable_expr(b)) {
        auto err = sql_error("42P17", std::format("functions in {} must be marked IMMUTABLE", what));
        if (at) return Unexpected(with_position(std::move(err.error()), uint32_t(at)));
        return err;
    }
    return b;
}

Expected<Binder::Checks> Binder::bind_checks(const Table& t)
{
    const auto in = doc_.scope(st_);
    std::vector<size_t> all(t.cols.size());
    std::iota(all.begin(), all.end(), size_t(0));
    LOGOS_TRY(auto r, bind_computed(t, all));
    for (const auto& c: t.checks) {
        LOGOS_TRY(auto e, bind_table_check(t, *c.expr));
        r.emplace_back(c.name, e);
    }
    return r;
}

Expected<Binder::Checks> Binder::bind_computed(const Table& t, const std::vector<size_t>& cols)
{
    const auto in = doc_.scope(st_);
    Checks r;
    // G4: the generated columns' values first, named "\x02<column>" (check_row
    // writes them into the row; the checks then see them).
    for (size_t i: cols) {
        if (!t.cols[i].generated) continue;
        LOGOS_TRY(auto e, bind_generated(t, i, false));
        r.emplace_back(std::format("\x02{}", i), e);
    }
    // G3b: the columns' domains' constraints first (a domain's base domain's
    // before its own), named "\x01<domain>\x01<constraint>" (empty: NOT NULL).
    for (size_t i: cols) {
        const auto& col = t.cols[i];
        if (!col.domain_elem) continue;
        auto d = st_.catalog().user_type_by_rid(col.domain_elem);
        if (!d) continue;
        auto v = mk(BK::column, col.type);
        v->set_index(int(i));
        set_key(*v);
        LOGOS_TRY(auto c, domain_checked(v, *d, 2));
        r.emplace_back(std::format("\x01{}\x01", d->name), std::move(c));
    }
    for (size_t i: cols) {
        const auto& col = t.cols[i];
        if (!col.domain) continue;
        std::vector<std::shared_ptr<const UserType>> chain;
        for (auto d = st_.catalog().user_type_by_rid(col.domain); d; d = d->parent ? st_.catalog().user_type_by_rid(d->parent) : nullptr) {
            chain.insert(chain.begin(), d);
        }
        // (H-R3: an array's elements: their domain's checks, by domain_check.)
        for (const auto& d: chain) {
            auto one = [&](const ExprH& check, const std::string& name) -> Expected<void> {
                LOGOS_TRY(auto c, bind_check_over(*domain_check_over(check, col.name), t));
                // PostgreSQL's messages name the column's domain (a base domain's checks too).
                // S6b2: the column's position after it, for its errors' places.
                r.emplace_back(std::format("\x01{}\x01{}\x01{}", chain.back()->name, name, i), std::move(c));
                return {};
            };
            if (d->not_null) { LOGOS_TRY_VOID(one(nullptr, "")); }
            for (const auto& c: d->checks) { LOGOS_TRY_VOID(one(c.expr, c.name)); }
        }
    }
    return r;
}

Expected<SExpr> Binder::bind_table_check(const Table& t, ExprRef x)
{
    const auto in = doc_.scope(st_);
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
    if (locks_.range && kind == 'r') n.privs |= priv::update;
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

void Binder::need_literal_schema(const SExpr& lit)
{
    if (!st_.catalog().has_roles() || !perm_as_.empty() || lit->get_val().null) return;
    const auto parts = name_parts(lit->get_val().s);
    if (parts.size() != 2) return;
    auto o = st_.catalog().schema_oid(parts[0]);
    if (!o) return;
    const auto it = literal_pos_.find(node_id(lit));
    need_schema(*o, it != literal_pos_.end() ? uint32_t(it->second.second) : 0);
}

void Binder::need_function(const Function& f)
{
    if (!temp_function && SessionCatalog::is_temp_id(f.oid)) temp_function = &f;
    if (!st_.catalog().has_roles() && !collect_relations) return;
    PermNeed n;
    n.rid = f.oid;
    n.kind = 'f';
    n.what = f.kind == 'p' ? "procedure" : "function";
    n.name = f.name;
    n.privs = priv::execute;
    if (auto as = perm_as()) n.as = *as;
    perms.push_back(std::move(n));
}

Expected<void> Binder::need_state(const SExpr& name)
{
    const auto& cat = st_.catalog();
    if (!cat.has_roles() || collect_relations) return {};
    const auto refused = [] { return sql_error("42809", "reeve_state takes the name of an actor's open state, \"module.actor.state\""); };
    if (name->get_kind() != BK::constant || name->get_val().null) return refused();
    const std::string_view s = name->get_val().s;
    const size_t c = s.rfind('.'), b = c == std::string_view::npos ? c : s.rfind('.', c - 1);
    if (b == std::string_view::npos) return refused();
    const auto schema = cat.schema_oid(s.substr(0, b));
    const auto v = schema ? cat.view(rel_key(*schema, std::format("{}_{}", s.substr(b + 1, c - b - 1), s.substr(c + 1)))) : nullptr;
    if (!v) return {};            // it is being made; who has none reads nothing (reeve/module.cpp, state_rows)
    PermNeed n;
    n.rid = v->oid;
    n.kind = 'r';
    n.what = "view";
    n.name = v->name;
    n.privs = priv::select;
    if (auto as = perm_as()) n.as = *as;
    perms.push_back(std::move(n));
    return {};
}

Expected<SExpr> Binder::bind_over_table(ExprRef e, const Table& t, const std::string& alias,
                                        std::shared_ptr<std::vector<uint8_t>> used, const char* clause)
{
    const auto in = doc_.scope(st_);
    Scope s;
    s.no_aggs = clause;
    LOGOS_TRY_VOID(push_target(s, t, alias, 0, used ? std::move(used) : target_read));   // G7b2: the target's columns read
    return expr(e, s);
}

// N-R5: an expression of the table itself (a generation expression, a check,
// an index's, a policy's): over its own columns, whatever view the statement
// writes through (bind_over_table names them as the view does).
Expected<SExpr> Binder::bind_over_base(ExprRef e, const Table& t, const std::string& alias,
                                       std::shared_ptr<std::vector<uint8_t>> used, const char* clause)
{
    auto tv = std::exchange(target_view, nullptr);
    auto r = bind_over_table(e, t, alias, std::move(used), clause);
    target_view = std::move(tv);
    return r;
}

Expected<void> Binder::push_target(Scope& s, const Table& t, const std::string& alias, int offset, std::shared_ptr<std::vector<uint8_t>> used,
                                   std::vector<SExpr>* quals)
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
    std::vector<SExpr> qs(tv->levels.size());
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

Expected<std::vector<SExpr>> Binder::target_view_quals()
{
    const auto in = doc_.scope(st_);
    Scope s;
    std::vector<SExpr> qs;
    LOGOS_TRY_VOID(push_target(s, *target_view->table, "", 0, nullptr, &qs));
    return qs;
}

Expected<std::vector<std::shared_ptr<std::vector<uint8_t>>>> Binder::target_view_reads()
{
    const auto in = doc_.scope(st_);
    std::vector<std::shared_ptr<std::vector<uint8_t>>> r(target_view->levels.size());
    level_used_ = &r;
    Scope s;
    std::vector<SExpr> qs;
    auto ok = push_target(s, *target_view->table, "", 0, nullptr, &qs);
    level_used_ = nullptr;
    LOGOS_TRY_VOID(std::move(ok));
    return r;
}

// P1a: one level of an automatically updatable view (PostgreSQL's
// view_query_is_auto_updatable, view_col_is_auto_updatable).
const char* Binder::view_level(const View& v, bool check_cols, ViewLevel& out)
{
    const auto in = doc_.scope(st_);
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
    std::vector<SAgg> aggs;
    std::vector<SWin> wins;
    std::vector<SSrf> srfs;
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
    for (size_t i = 0; i < plan->get_types().size(); i++) {
        Column c;
        c.name = i < v->cols.size() ? v->cols[i] : plan->get_names()[i];
        c.type = plan->get_types()[i].id == TypeId::unknown ? SqlType{TypeId::text} : plan->get_types()[i];
        t->cols.push_back(std::move(c));
    }
    number_columns(*t);
    return t;
}

}   // namespace memoria::sql

