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

// M4 B1 (docs/sql-binder-writ-design.md): L2's items for expressions, and their law: every
// expression of every statement of the PostgreSQL regression inputs (tests/pgdiff/inputs),
// written as L2 (l3::l2_of) and read back (l3::l2_to_ast), is itself, positions included.
// B3b: so is every query (its subqueries' too, and an expression's).

#include "../../dsl-engine/sql/lib/analyze/analyze.hpp"
#include "../../dsl-engine/sql/lib/analyze/expr_builder.hpp"
#include "../../dsl-engine/sql/lib/analyze/l3.hpp"
#include "../../dsl-engine/sql/lib/front/front.hpp"
#include "../../dsl-engine/sql/lib/ir/l3_ir.hpp"
#include "sql_corpus.hpp"

#include <memoria/sql/errors.hpp>
#include <memoria/sql/parser.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <string>

namespace {

using namespace memoria::sql;
using EK = ast::EK;

// ---- every expression of a statement (its roots: a subexpression is its root's)

struct Roots {
    std::function<void(ExprRef)> on;
    // B3b: a statement's queries not inside another query (an expression's subquery is
    // its expression's).
    std::function<void(QueryRef)> on_query;
    int depth = 0;

    void expr(ExprRef e)
    {
        if (!e) return;
        if (e.kind() == EK::func && !e.op().empty() && uint8_t(e.op()[0]) < 0x20) {
            // UPDATE's targets as the parse writes them ("\x01array_set", "\x01field_set",
            // "\x01multiassign", "\x01set_error"; a control character first, the
            // literal's \x01a one character): B4's items; their operands are
            // expressions, an array_set's subscripts (args from 2) their bounds.
            const auto as = e.args();
            for (size_t i = 0; i < as.size(); i++) {
                const ExprRef a = as[i];
                if (a && e.op() == "\x01array_set" && i >= 2 && a.kind() == EK::subscript) exprs(a.args());
                else expr(a);
            }
            return;
        }
        if (on) on(e);
        depth++;
        inner(e);
        depth--;
    }
    // The queries under an expression: their expressions are roots of their own.
    void inner(ExprRef e)
    {
        if (e.query()) query(e.query());   // B3d3: the parse's subqueries are L2 items
        for (ExprRef a: e.args()) {
            if (a) inner(a);
        }
        if (e.else_()) inner(e.else_());
        if (e.filter()) inner(e.filter());
    }
    std::vector<ast::QueryP> kept;   // the ASTs made of L2 queries, the roots' nodes'
    void exprs(const auto& xs)
    {
        for (size_t i = 0; i < xs.size(); i++) expr(xs[i]);
    }
    void items(const std::vector<ast::SelectItem>& xs)
    {
        for (const auto& i: xs) expr(i.expr);
    }
    void order(const std::vector<ast::OrderItem>& xs)
    {
        for (const auto& o: xs) expr(o.expr);
    }
    void table(const ast::TableRef& t)
    {
        if (t.query) walk(*t.query, QueryRef());
        if (t.left) table(*t.left);
        if (t.right) table(*t.right);
        expr(t.on);
        exprs(t.args);
    }
    // B6e3: a query read as L2, walked over its AST made (kept: the roots' nodes').
    void query(QueryRef r)
    {
        if (on_query && depth == 0) on_query(r);
        kept.push_back(query_ast(r, nullptr));
        walk(*kept.back(), r);
    }
    // `r`: the query's L2 reading (none: a part of one, its WITH statements not walked).
    void walk(const ast::Query& q, QueryRef r)
    {
        const bool top = depth == 0;
        depth++;
        struct Out {
            int& d;
            ~Out() { d--; }
        } out{depth};
        if (q.left) walk(*q.left, QueryRef());
        if (q.right) walk(*q.right, QueryRef());
        for (const auto& r: q.values) exprs(r);
        exprs(q.distinct_on);
        items(q.items);
        for (const auto& t: q.from) {
            if (t) table(*t);
        }
        expr(q.where);
        exprs(q.group);
        expr(q.having);
        order(q.order);
        expr(q.limit);
        expr(q.offset);
        for (const auto& c: q.with) {
            if (c.query) walk(*c.query, QueryRef());
        }
        if (top && r) {   // B2c4c: a nested one's statement is L2's mark
            for (const CteRef c: r.with()) {
                if (const DmlRef x = c.stmt()) dml(x);
            }
        }
    }
    // B4d: a DML statement's parts, through its reading (the parse's are L2 items).
    void dml(DmlRef d)
    {
        if (d.query()) query(d.query());
        // An assignment's subscripts (t(a[i])) are the statement's target: their bounds
        // are expressions.
        for (const Exprs r: d.col_subs()) {
            for (ExprRef x: r) {
                if (x) exprs(x.args());
            }
        }
        for (const SetRef x: d.sets()) expr(x.expr().ref());
        for (const RangeRef t: d.from()) {
            kept_ranges.push_back(range_ast(t, nullptr));
            table(*kept_ranges.back());
        }
        expr(d.where().ref());
        for (const ItemRef i: d.returning()) expr(i.expr());
        for (const CteRef c: d.with()) {
            if (c.query()) query(c.query());
            if (const DmlRef x = c.stmt()) dml(x);
        }
    }
    std::vector<ast::TableRefP> kept_ranges;
    void stmt(const ast::Stmt& s)
    {
        if (s.kind == ast::SK::copy) {   // B4e: an L2 item
            expr(CopyRef(s).where().ref());
            for (const auto& m: statements_of(s)) stmt(*m);   // B6d: its statement
            return;
        }
        if (s.kind == ast::SK::insert || s.kind == ast::SK::update || s.kind == ast::SK::delete_ || s.kind == ast::SK::merge) {
            dml(s);
            for (const auto& m: statements_of(s)) {   // B6d
                if (m) stmt(*m);
            }
            return;
        }
        if (const QueryH q = statement_query(s)) query(*q);
        if (is_utility(s.kind)) {   // B5a: CALL's, EXECUTE's, EXPLAIN EXECUTE's
            expr(UtilRef(s).call());
            exprs(UtilRef(s).args());
        }
        // B5d-B5f: the families' expressions, read through their readers.
        if (is_type_def(s.kind)) {
            for (const auto& c: TypeDefRef(s).columns()) {
                expr(c.default_);
                expr(c.generated);
            }
            for (const auto& c: TypeDefRef(s).checks()) expr(c.expr);
        }
        if (s.kind == ast::SK::create_trigger) expr(AttachedRef(s).trig().when);
        if (s.kind == ast::SK::policy) {
            const auto d = AttachedRef(s).policy();
            expr(d.using_);
            expr(d.check);
        }
        if (is_routine(s.kind) && RoutineRef(s).has_fn()) {
            const auto d = RoutineRef(s).fn();
            for (const auto& a: d.args) expr(a.def);
            expr(d.return_expr);
            for (const auto& x: d.atomic) {
                if (x) stmt(*x);
            }
        }
        if (s.kind == ast::SK::create_index) {
            exprs(IndexRef(s).index_exprs());
            expr(IndexRef(s).where());
        }
        if (s.kind == ast::SK::alter_table) {   // B5g3
            const AlterRef a(s);
            for (const auto& c: a.columns()) {
                expr(c.default_);
                expr(c.generated);
            }
            for (const auto& c: a.checks()) expr(c.expr);
            expr(a.using_expr());
            expr(a.default_());
            if (const auto b = a.part_bound()) {
                exprs(b->values);
                exprs(b->lower);
                exprs(b->upper);
            }
        }
        if (s.kind == ast::SK::create_table) {   // B5g2
            const CreateTableRef t(s);
            for (const auto& c: t.columns()) {
                expr(c.default_);
                expr(c.generated);
            }
            for (const auto& c: t.checks()) expr(c.expr);
            exprs(t.args());
            if (const auto ps = t.part_spec()) {
                for (const auto& k: ps->keys) expr(k.expr);
            }
            if (const auto b = t.part_bound()) {
                exprs(b->values);
                exprs(b->lower);
                exprs(b->upper);
            }
        }
        // (B6b: every family's fields its item's, read above)
        for (const auto& m: is_routine(s.kind) ? std::vector<ast::StmtP>{} : statements_of(s)) {   // B6d (a routine's: fn().atomic above)
            if (m) stmt(*m);
        }
    }
};

// ---- an expression against another, field by field (Expr::src aside: a stored
// expression's text, L1's)

// What an L2 node read by ExprRef holds.
bool plain(ExprRef e)
{
    if (!e) return true;
    if (e.query() || e.over() || e.json() || !e.agg_order().empty() || e.kind() == EK::json_ctor || e.kind() == EK::is_json) return false;
    for (ExprRef a: e.args()) {
        if (!plain(a)) return false;
    }
    return plain(e.else_()) && plain(e.filter());
}

struct Alike {
    std::string where;
    bool l2_only = true;   // B2c2a: every node of b an L2 node; B2c2c: either, counted
    size_t l2_nodes = 0, nodes = 0;

    bool fail(std::string what)
    {
        if (where.empty()) where = std::move(what);
        return false;
    }
    bool expr(ExprRef a, ExprRef b)
    {
        if (bool(a) != bool(b)) return fail("an operand's presence");
        if (!a) return true;
        nodes++;
        if (b.is_l2()) l2_nodes++;
        else if (l2_only) return fail("not an L2 node");
        const std::string k = std::format("kind {}", int(a.kind()));
        if (a.kind() != b.kind()) return fail(std::format("{} read as kind {}", k, int(b.kind())));
        if (a.pos() != b.pos() || a.op_pos() != b.op_pos()) return fail(k + ": a position");
        if (a.lit() != b.lit() || a.text() != b.text() || a.qual() != b.qual() || a.op() != b.op() || a.param() != b.param()) {
            return fail(std::format("{}: its names ({} {} {} / {} {} {})", k, a.text(), a.qual(), a.op(), b.text(), b.qual(), b.op()));
        }
        if (a.distinct() != b.distinct() || a.star() != b.star() || a.negated() != b.negated() || a.symmetric() != b.symmetric() ||
            a.parens() != b.parens() || a.sql_syntax() != b.sql_syntax() || a.within_group() != b.within_group() ||
            a.variadic() != b.variadic()) {
            return fail(k + ": a flag");
        }
        if (a.arg_names() != b.arg_names() || a.arg_name_pos() != b.arg_name_pos()) return fail(k + ": the arguments' names");
        if (a.kind() == EK::cast) {
            const auto x = a.type(), y = b.type();
            if (x.name != y.name || x.m1 != y.m1 || x.m2 != y.m2 || x.collation != y.collation || x.pos != y.pos || x.coll_pos != y.coll_pos) {
                return fail(k + ": the type");
            }
        }
        const auto xs = a.args(), ys = b.args();
        if (xs.size() != ys.size()) return fail(std::format("{}: {} operands read as {}", k, xs.size(), ys.size()));
        size_t i = 0;
        for (ExprRef y: ys) {
            if (!expr(xs[i++], y)) return false;
        }
        return expr(a.else_(), b.else_()) && expr(a.filter(), b.filter()) && query(a.query(), b.query()) && window(a.over(), b.over()) &&
               sorts(a.agg_order(), b.agg_order(), k + ": its ORDER BY");
    }

    // B3c: the readings of a query's parts alike.
    bool names(NameRefs a, NameRefs b, std::string_view what) { return a.strings() == b.strings() || fail(std::format("{}: names", what)); }
    bool exprs(Exprs a, Exprs b, std::string_view what)
    {
        if (a.size() != b.size()) return fail(std::format("{}: {} expressions read as {}", what, a.size(), b.size()));
        for (size_t i = 0; i < a.size(); i++) {
            if (!expr(a[i], b[i])) return false;
        }
        return true;
    }
    bool sorts(Sorts a, Sorts b, std::string_view what)
    {
        if (a.size() != b.size()) return fail(std::format("{}: {} sort keys read as {}", what, a.size(), b.size()));
        for (size_t i = 0; i < a.size(); i++) {
            if (a[i].desc() != b[i].desc() || a[i].nulls() != b[i].nulls()) return fail(std::format("{}: a sort key", what));
            if (!expr(a[i].expr(), b[i].expr())) return false;
        }
        return true;
    }
    bool window(WindowRef a, WindowRef b)
    {
        if (bool(a) != bool(b)) return fail("a window's presence");
        if (!a) return true;
        if (a.name() != b.name() || a.ref() != b.ref() || a.mode() != b.mode() || a.exclude() != b.exclude() || a.between() != b.between() ||
            a.bare() != b.bare() || a.pos() != b.pos()) {
            return fail("a window");
        }
        const auto sa = a.start(), sb = b.start(), ea = a.end(), eb = b.end();
        if (sa.kind != sb.kind || sa.pos != sb.pos || ea.kind != eb.kind || ea.pos != eb.pos) return fail("a window's frame");
        return exprs(a.partition(), b.partition(), "PARTITION BY") && sorts(a.order(), b.order(), "a window's ORDER BY") && expr(sa.n, sb.n) &&
               expr(ea.n, eb.n);
    }
    bool range(RangeRef a, RangeRef b)
    {
        if (bool(a) != bool(b)) return fail("a range's presence");
        if (!a) return true;
        const std::string k = std::format("range {} \"{}\"", int(a.kind()), a.name());
        if (a.kind() != b.kind()) return fail(std::format("{}: read as kind {}", k, int(b.kind())));
        if (a.pos() != b.pos() || a.name_end() != b.name_end() || a.col_defs_pos() != b.col_defs_pos()) return fail(k + ": a place");
        if (a.schema() != b.schema() || a.name() != b.name() || a.alias() != b.alias()) return fail(k + ": schema, name or alias");
        if (a.join() != b.join() || a.natural() != b.natural() || a.lateral() != b.lateral() || a.ordinality() != b.ordinality() ||
            a.only() != b.only() || a.variadic() != b.variadic() || a.has_col_defs() != b.has_col_defs()) {
            return fail(k + ": a flag");
        }
        if (a.arg_name_pos() != b.arg_name_pos()) return fail(k + ": arg_name_pos");
        const auto da = a.col_defs(), db = b.col_defs();
        if (da.size() != db.size()) return fail(k + ": the column definitions' number");
        for (size_t i = 0; i < da.size(); i++) {
            const auto &x = da[i].type, &y = db[i].type;
            if (da[i].name != db[i].name || x.name != y.name || x.m1 != y.m1 || x.m2 != y.m2 || x.pos != y.pos) return fail(k + ": a column definition");
        }
        return names(a.col_aliases(), b.col_aliases(), k) && names(a.using_cols(), b.using_cols(), k) && names(a.arg_names(), b.arg_names(), k) &&
               exprs(a.args(), b.args(), k) && expr(a.on(), b.on()) && query(a.query(), b.query()) && range(a.left(), b.left()) &&
               range(a.right(), b.right());
    }
    bool query(QueryRef a, QueryRef b)
    {
        if (bool(a) != bool(b)) return fail("a query's presence");
        if (!a) return true;
        if (a.pos() != b.pos()) return fail(std::format("a query: pos {} read as {}", a.pos(), b.pos()));
        if (a.op() != b.op() || a.all() != b.all() || a.is_values() != b.is_values() || a.distinct() != b.distinct() ||
            a.with_ties() != b.with_ties() || a.recursive() != b.recursive() || a.locking() != b.locking() || a.has_grouping_sets() != b.has_grouping_sets()) {
            return fail("a query: a flag");
        }
        const ExprRows va = a.values(), vb = b.values();
        if (va.size() != vb.size()) return fail("VALUES: its rows' number");
        for (size_t i = 0; i < va.size(); i++) {
            if (!exprs(va[i], vb[i], "a VALUES row")) return false;
        }
        const auto ia = a.items(), ib = b.items();
        if (ia.size() != ib.size()) return fail(std::format("a query: {} targets read as {}", ia.size(), ib.size()));
        for (size_t i = 0; i < ia.size(); i++) {
            if (ia[i].alias() != ib[i].alias() || ia[i].star() != ib[i].star() || ia[i].star_qual() != ib[i].star_qual() || ia[i].pos() != ib[i].pos()) {
                return fail("a target: alias, star or place");
            }
            if (!expr(ia[i].expr(), ib[i].expr())) return false;
        }
        const Ranges fa = a.from(), fb = b.from();
        if (fa.size() != fb.size()) return fail("FROM's length");
        for (size_t i = 0; i < fa.size(); i++) {
            if (!range(fa[i], fb[i])) return false;
        }
        if (a.grouping_sets() != b.grouping_sets()) return fail("the grouping sets");
        const Windows wa = a.windows(), wb = b.windows();
        if (wa.size() != wb.size()) return fail("WINDOW's length");
        for (size_t i = 0; i < wa.size(); i++) {
            if (!window(wa[i], wb[i])) return false;
        }
        const auto ca = a.with(), cb = b.with();
        if (ca.size() != cb.size()) return fail("WITH's length");
        for (size_t i = 0; i < ca.size(); i++) {
            if (ca[i].name() != cb[i].name() || ca[i].pos() != cb[i].pos() || ca[i].modifies() != cb[i].modifies()) return fail("a WITH query");
            if (!names(ca[i].cols(), cb[i].cols(), "a WITH query")) return false;
            if (ca[i].modifies()) {   // B2c4c: a query's, L2's mark; B4b: a DML statement's, its statement
                if (!dml(ca[i].stmt(), cb[i].stmt())) return false;
                continue;
            }
            if (!query(ca[i].query(), cb[i].query())) return false;
        }
        return query(a.left(), b.left()) && query(a.right(), b.right()) && exprs(a.distinct_on(), b.distinct_on(), "DISTINCT ON") &&
               expr(a.where(), b.where()) && exprs(a.group(), b.group(), "GROUP BY") && expr(a.having(), b.having()) &&
               sorts(a.order(), b.order(), "ORDER BY") && expr(a.limit(), b.limit()) && expr(a.offset(), b.offset());
    }
    bool positions(Positions a, Positions b, std::string_view what)
    {
        if (a.size() != b.size()) return fail(std::format("{}: {} places read as {}", what, a.size(), b.size()));
        for (size_t i = 0; i < a.size(); i++) {
            if (a[i] != b[i]) return fail(std::format("{}: a place", what));
        }
        return true;
    }
    bool sets(SetRefs a, SetRefs b, std::string_view what)
    {
        if (a.size() != b.size()) return fail(std::format("{}: {} SET items read as {}", what, a.size(), b.size()));
        for (size_t i = 0; i < a.size(); i++) {
            if (a[i].name() != b[i].name()) return fail(std::format("{}: a SET item's name", what));
            if (!expr(a[i].expr().ref(), b[i].expr().ref())) return false;
        }
        return true;
    }
    // B4b: a DML statement's two readings.
    bool dml(DmlRef a, DmlRef b)
    {
        if (bool(a) != bool(b)) return fail("a statement's presence");
        if (!a) return true;
        const std::string k = std::format("statement {} \"{}\"", int(a.kind()), a.name());
        if (a.kind() != b.kind()) return fail(std::format("{}: read as kind {}", k, int(b.kind())));
        if (a.pos() != b.pos() || a.name_pos() != b.name_pos()) return fail(k + ": a place");
        if (a.schema() != b.schema() || a.name() != b.name() || a.alias() != b.alias() || a.only() != b.only()) {
            return fail(k + ": its target");
        }
        if (a.overriding() != b.overriding() || a.with_recursive() != b.with_recursive() || a.merge_action() != b.merge_action() ||
            a.merge_pass() != b.merge_pass() || a.merge_pass_qual() != b.merge_pass_qual()) {
            return fail(k + ": a flag");
        }
        if (!names(a.cols(), b.cols(), k) || !positions(a.col_pos(), b.col_pos(), k + ": columns")) return false;
        const auto fa = a.col_fields(), fb = b.col_fields();
        if (fa.size() != fb.size()) return fail(k + ": the field paths' number");
        for (size_t i = 0; i < fa.size(); i++) {
            if (!names(fa[i], fb[i], k + ": a field path")) return false;
        }
        const ExprRows sa = a.col_subs(), sb = b.col_subs();
        if (sa.size() != sb.size()) return fail(k + ": the subscripts' number");
        for (size_t i = 0; i < sa.size(); i++) {
            if (!exprs(sa[i], sb[i], k + ": a column's subscripts")) return false;
        }
        if (!query(a.query(), b.query()) || !sets(a.sets(), b.sets(), k) || !positions(a.set_pos(), b.set_pos(), k + ": SET")) return false;
        const Ranges ra = a.from(), rb = b.from();
        if (ra.size() != rb.size()) return fail(k + ": FROM's length");
        for (size_t i = 0; i < ra.size(); i++) {
            if (!range(ra[i], rb[i])) return false;
        }
        if (!expr(a.where().ref(), b.where().ref())) return false;
        const ConflictRef oa = a.on_conflict(), ob = b.on_conflict();
        if (bool(oa) != bool(ob)) return fail(k + ": ON CONFLICT's presence");
        if (oa) {
            if (oa.constraint() != ob.constraint() || oa.update() != ob.update()) return fail(k + ": ON CONFLICT");
            if (!names(oa.cols(), ob.cols(), k + ": ON CONFLICT") || !exprs(oa.exprs(), ob.exprs(), k + ": ON CONFLICT's keys") ||
                !expr(oa.index_where().ref(), ob.index_where().ref()) || !sets(oa.sets(), ob.sets(), k + ": DO UPDATE") ||
                !expr(oa.where().ref(), ob.where().ref())) {
                return false;
            }
        }
        const auto ia = a.returning(), ib = b.returning();
        if (ia.size() != ib.size()) return fail(k + ": RETURNING's length");
        for (size_t i = 0; i < ia.size(); i++) {
            if (ia[i].alias() != ib[i].alias() || ia[i].star() != ib[i].star() || ia[i].star_qual() != ib[i].star_qual() || ia[i].pos() != ib[i].pos()) {
                return fail(k + ": a RETURNING item");
            }
            if (!expr(ia[i].expr(), ib[i].expr())) return false;
        }
        const Whens wa = a.merge_whens(), wb = b.merge_whens();
        if (wa.size() != wb.size()) return fail(k + ": WHEN's number");
        for (size_t i = 0; i < wa.size(); i++) {
            const WhenRef x = wa[i], y = wb[i];
            if (x.match() != y.match() || x.action() != y.action() || x.default_values() != y.default_values() || x.overriding() != y.overriding() ||
                x.pos() != y.pos()) {
                return fail(k + ": a WHEN clause");
            }
            if (!expr(x.cond().ref(), y.cond().ref()) || !sets(x.sets(), y.sets(), k + ": WHEN") || !positions(x.set_pos(), y.set_pos(), k + ": WHEN") ||
                !names(x.cols(), y.cols(), k + ": WHEN") || !positions(x.col_pos(), y.col_pos(), k + ": WHEN") ||
                !exprs(x.values(), y.values(), k + ": WHEN's values")) {
                return false;
            }
        }
        const auto ca = a.with(), cb = b.with();
        if (ca.size() != cb.size()) return fail(k + ": WITH's length");
        for (size_t i = 0; i < ca.size(); i++) {
            if (ca[i].name() != cb[i].name() || ca[i].pos() != cb[i].pos() || ca[i].modifies() != cb[i].modifies()) return fail(k + ": a WITH query");
            if (!names(ca[i].cols(), cb[i].cols(), k + ": a WITH query")) return false;
            if (!(ca[i].modifies() ? dml(ca[i].stmt(), cb[i].stmt()) : query(ca[i].query(), cb[i].query()))) return false;
        }
        return true;
    }
};


struct Diff {
    std::string where;

    bool fail(std::string what)
    {
        if (where.empty()) where = std::move(what);
        return false;
    }
    bool type(const ast::TypeName& a, const ast::TypeName& b, const char* w)
    {
        if (a.name != b.name || a.m1 != b.m1 || a.m2 != b.m2 || a.collation != b.collation) return fail(std::format("{}: the type", w));
        if (a.pos != b.pos || a.coll_pos != b.coll_pos) return fail(std::format("{}: the type's positions", w));
        return true;
    }
    bool format(const ast::JsonFormat& a, const ast::JsonFormat& b)
    {
        if (a.json != b.json || a.encoding != b.encoding || a.pos != b.pos || a.enc_pos != b.enc_pos) return fail("a JSON format");
        return true;
    }
    bool behavior(const ast::JsonClause::Behavior& a, const ast::JsonClause::Behavior& b)
    {
        if (a.kind != b.kind || a.def != b.def || a.pos != b.pos) return fail("a JSON behavior");
        return true;
    }
    // B3d4: JSON_TABLE's parts.
    bool jcols(const std::vector<ast::JsonTableCol>& a, const std::vector<ast::JsonTableCol>& b)
    {
        if (a.size() != b.size()) return fail("JSON_TABLE: the columns' number");
        for (size_t i = 0; i < a.size(); i++) {
            const auto &x = a[i], &y = b[i];
            if (x.kind != y.kind || x.name != y.name || x.pos != y.pos || x.path != y.path || x.path_pos != y.path_pos) {
                return fail("JSON_TABLE: a column");
            }
            if (bool(x.fn) != bool(y.fn)) return fail("JSON_TABLE: a column's call, a writer's input on one side");
            if (!expr(x.call, y.call) || !jcols(x.cols, y.cols)) return false;
        }
        return true;
    }
    bool jtable(const ast::JsonTable* a, const ast::JsonTable* b)
    {
        if (!a || !b) return a == b || fail("JSON_TABLE on one side");
        if (a->path_name != b->path_name || a->name_pos != b->name_pos || a->names != b->names) return fail("JSON_TABLE: its path's name or PASSING's");
        if (!format(a->format, b->format) || !behavior(a->on_error, b->on_error)) return false;
        if (a->formats.size() != b->formats.size() || a->passing.size() != b->passing.size()) return fail("JSON_TABLE: PASSING");
        for (size_t i = 0; i < a->formats.size(); i++) {
            if (!format(a->formats[i], b->formats[i])) return false;
        }
        for (size_t i = 0; i < a->passing.size(); i++) {
            if (!expr(a->passing[i], b->passing[i])) return false;
        }
        return expr(a->context, b->context) && expr(a->path, b->path) && jcols(a->cols, b->cols);
    }
    bool json(const ast::JsonClause* a, const ast::JsonClause* b)
    {
        if (!a || !b) return a == b || fail("the JSON clauses");
        if (a->form != b->form || a->absent != b->absent || a->unique != b->unique || a->returning != b->returning ||
            a->names != b->names || a->wrapper != b->wrapper || a->quotes != b->quotes || a->column != b->column) {
            return fail("the JSON clauses");
        }
        if (a->formats.size() != b->formats.size()) return fail("the JSON formats' number");
        for (size_t i = 0; i < a->formats.size(); i++) {
            if (!format(a->formats[i], b->formats[i])) return false;
        }
        if (a->ret_pos != b->ret_pos) return fail("RETURNING's position");
        return format(a->format, b->format) && format(a->ret_format, b->ret_format) && type(a->ret, b->ret, "RETURNING") &&
               behavior(a->on_empty, b->on_empty) && behavior(a->on_error, b->on_error);
    }
    bool order(const std::vector<ast::OrderItem>& a, const std::vector<ast::OrderItem>& b)
    {
        if (a.size() != b.size()) return fail("an ORDER BY's length");
        for (size_t i = 0; i < a.size(); i++) {
            if (a[i].desc != b[i].desc || a[i].nulls != b[i].nulls) return fail("a sort key");
            if (!expr(a[i].expr, b[i].expr)) return false;
        }
        return true;
    }
    bool bound(const ast::FrameBound& a, const ast::FrameBound& b)
    {
        if (a.kind != b.kind || a.pos != b.pos) return fail("a frame bound");
        return expr(a.n, b.n);
    }
    bool window(const ast::WindowDef* a, const ast::WindowDef* b)
    {
        if (!a || !b) return a == b || fail("OVER");
        if (a->mode != b->mode || a->exclude != b->exclude || a->between != b->between || a->ref != b->ref || a->bare != b->bare) {
            return fail("a window");
        }
        if (a->pos != b->pos) return fail("a window's position");
        if (a->partition.size() != b->partition.size()) return fail("PARTITION BY's length");
        for (size_t i = 0; i < a->partition.size(); i++) {
            if (!expr(a->partition[i], b->partition[i])) return false;
        }
        if (!order(a->order, b->order)) return false;
        if (a->mode == ast::FrameMode::none) return true;
        return bound(a->start, b->start) && bound(a->end, b->end);
    }
    bool names(const std::vector<std::string>& a, const std::vector<std::string>& b, std::string_view what)
    {
        return a == b || fail(std::format("{}: names", what));
    }
    bool exprs(const std::vector<ExprH>& a, const std::vector<ExprH>& b, std::string_view what)
    {
        if (a.size() != b.size()) return fail(std::format("{}: {} expressions read as {}", what, a.size(), b.size()));
        for (size_t i = 0; i < a.size(); i++) {
            if (!expr(a[i], b[i])) return false;
        }
        return true;
    }
    bool table(const ast::TableRef* a, const ast::TableRef* b)
    {
        if (!a || !b) return a == b || fail("a range present on one side");
        const std::string k = std::format("range {} \"{}\"", int(a->kind), a->name);
        if (a->kind != b->kind) return fail(std::format("{}: read as kind {}", k, int(b->kind)));
        if (a->pos != b->pos || a->name_end != b->name_end || a->col_defs_pos != b->col_defs_pos) return fail(std::format("{}: a place", k));
        if (a->schema != b->schema || a->name != b->name || a->alias != b->alias) return fail(std::format("{}: schema, name or alias", k));
        if (!names(a->col_aliases, b->col_aliases, k) || !names(a->using_cols, b->using_cols, k) || !names(a->arg_names, b->arg_names, k)) return false;
        if (a->join != b->join || a->natural != b->natural || a->lateral != b->lateral || a->ordinality != b->ordinality || a->only != b->only ||
            a->variadic != b->variadic || a->has_col_defs != b->has_col_defs) {
            return fail(std::format("{}: a flag", k));
        }
        if (!a->arg_names.empty() && a->arg_name_pos != b->arg_name_pos) return fail(std::format("{}: arg_name_pos", k));
        if (a->col_defs.size() != b->col_defs.size()) return fail(std::format("{}: the column definitions' number", k));
        for (size_t i = 0; i < a->col_defs.size(); i++) {
            if (a->col_defs[i].name != b->col_defs[i].name) return fail(std::format("{}: a column definition's name", k));
            if (!type(a->col_defs[i].type, b->col_defs[i].type, "a column definition")) return false;
        }
        if (!jtable(a->jtable.get(), b->jtable.get())) return false;
        return exprs(a->args, b->args, k) && expr(a->on, b->on) && query(a->query.get(), b->query.get()) &&
               table(a->left.get(), b->left.get()) && table(a->right.get(), b->right.get());
    }
    bool query(const ast::Query* a, const ast::Query* b)
    {
        if (!a || !b) return a == b || fail("a query present on one side");
        if (a->pos != b->pos) return fail(std::format("a query: pos {} read as {}", a->pos, b->pos));
        if (a->op != b->op || a->all != b->all || a->is_values != b->is_values || a->distinct != b->distinct || a->with_ties != b->with_ties ||
            a->recursive != b->recursive || a->locking != b->locking) {
            return fail("a query: a flag");
        }
        if (a->values.size() != b->values.size()) return fail("VALUES: its rows' number");
        for (size_t i = 0; i < a->values.size(); i++) {
            if (!exprs(a->values[i], b->values[i], "a VALUES row")) return false;
        }
        if (a->items.size() != b->items.size()) return fail(std::format("a query: {} targets read as {}", a->items.size(), b->items.size()));
        for (size_t i = 0; i < a->items.size(); i++) {
            const auto& x = a->items[i];
            const auto& y = b->items[i];
            if (x.alias != y.alias || x.star != y.star || x.star_qual != y.star_qual || x.pos != y.pos) return fail("a target: alias, star or place");
            if (!expr(x.expr, y.expr)) return false;
        }
        if (a->from.size() != b->from.size()) return fail("FROM's length");
        for (size_t i = 0; i < a->from.size(); i++) {
            if (!table(a->from[i].get(), b->from[i].get())) return false;
        }
        if (a->grouping_sets != b->grouping_sets) return fail("the grouping sets");
        if (a->windows.size() != b->windows.size()) return fail("WINDOW's length");
        for (size_t i = 0; i < a->windows.size(); i++) {
            if (a->windows[i].first != b->windows[i].first) return fail("a WINDOW's name");
            if (!window(a->windows[i].second.get(), b->windows[i].second.get())) return false;
        }
        if (a->with.size() != b->with.size()) return fail("WITH's length");
        for (size_t i = 0; i < a->with.size(); i++) {
            const auto& x = a->with[i];
            const auto& y = b->with[i];
            const bool xm = x.dml || x.modifies, ym = y.dml || y.modifies;
            if (x.name != y.name || x.pos != y.pos || xm != ym) return fail("a WITH query's name or place");
            if (!names(x.cols, y.cols, "a WITH query")) return false;
            if (xm) continue;   // B2c4c: a nested data-modifying one, L2's mark (its statement B4's)
            if (!query(x.query.get(), y.query.get())) return false;
        }
        return query(a->left.get(), b->left.get()) && query(a->right.get(), b->right.get()) && exprs(a->distinct_on, b->distinct_on, "DISTINCT ON") &&
               expr(a->where, b->where) && exprs(a->group, b->group, "GROUP BY") && expr(a->having, b->having) &&
               order(a->order, b->order) && expr(a->limit, b->limit) && expr(a->offset, b->offset);
    }
    // B2c4c2: an expression is an L2 node, compared by Alike, accessor by accessor.
    bool expr(ExprRef a, ExprRef b)
    {
        Alike x;
        x.l2_only = false;   // a JSON_TABLE column's call: a writer's input
        if (!x.expr(a, b)) return fail(x.where);
        return true;
    }
};

}   // namespace

TEST_CASE("sql l2: B1, every expression of the regression inputs reads back from L2 as itself", "[sql][l2]")
{
    size_t files = 0, exprs = 0, round = 0;
    std::map<std::string, size_t> skipped;      // not held (a subquery): how often
    std::map<std::string, std::string> broken;  // the difference: the first statement of it
    for (const auto& f: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (f.path().extension() != ".sql") continue;
        files++;
        std::ifstream in(f.path());
        std::stringstream ss;
        ss << in.rdbuf();
        for (const auto& st: sql_corpus::statements(ss.str())) {
            auto parsed = parse_sql(st);
            if (!parsed) continue;
            Roots roots;
            roots.on = [&](ExprRef e) {
                exprs++;
                auto t = l3::l2_of(e);
                if (!t) {
                    if (sqlstate(t.error()) == "0A000") {
                        skipped[sql_message(t.error())]++;
                        return;
                    }
                    broken.try_emplace(std::format("written (kind {}, {}): {}", int(e.kind()), e.op(), sql_message(t.error())), f.path().filename().string() + ": " + st);
                    return;
                }
                auto back = l3::l2_to_ast(t->root());
                if (!back) {
                    broken.try_emplace("read: " + sql_message(back.error()), f.path().filename().string() + ": " + st);
                    return;
                }
                Diff d;
                if (!d.expr(e, *back)) {
                    broken.try_emplace(std::format("{} (a root of kind {}, {})", d.where, int(e.kind()), e.op()), f.path().filename().string() + ": " + st);
                    return;
                }
                round++;
            };
            for (const auto& s: *parsed) {
                if (s) roots.stmt(*s);
            }
        }
    }
    std::string skips;
    for (const auto& [what, n]: skipped) skips += std::format("\n  {} x {}", n, what);
    for (const auto& [what, where]: broken) UNSCOPED_INFO(what << "\n    " << where.substr(0, 400));
    CHECK(broken.empty());
    CHECK(files > 100);
    CHECK(round > 10000);
    WARN(std::format("sql l2 B1: {} files, {} expressions, {} read back as themselves; not held:{}", files, exprs, round, skips));
}

// B3b: every query of the regression inputs, written as L2 (l3::l2_of) and read back
// (l3::l2_query_ast), is itself: its names, targets and ranges as written, its places.
// B3d1: so is query_ast of its reading as an L2 item.
TEST_CASE("sql l2: B3b, every query of the regression inputs reads back from L2 as itself", "[sql][l2]")
{
    size_t queries = 0, round = 0;
    std::map<std::string, size_t> skipped;
    std::map<std::string, std::string> broken;
    for (const auto& f: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (f.path().extension() != ".sql") continue;
        std::ifstream in(f.path());
        std::stringstream ss;
        ss << in.rdbuf();
        for (const auto& st: sql_corpus::statements(ss.str())) {
            auto parsed = parse_sql(st);
            if (!parsed) continue;
            Roots roots;
            roots.on_query = [&](QueryRef q) {
                queries++;
                auto doc = l3::l2_of(q);
                if (!doc) {
                    if (sqlstate(doc.error()) == "0A000") {
                        skipped[sql_message(doc.error())]++;
                        return;
                    }
                    broken.try_emplace("written: " + sql_message(doc.error()), f.path().filename().string() + ": " + st);
                    return;
                }
                auto back = l3::l2_query_ast(*doc);
                if (!back) {
                    broken.try_emplace("read: " + sql_message(back.error()), f.path().filename().string() + ": " + st);
                    return;
                }
                const ast::QueryP qa = query_ast(q);   // B6e3: the query read as L2, its AST made
                Diff d;
                if (!d.query(qa.get(), back->get())) {
                    broken.try_emplace(d.where, f.path().filename().string() + ": " + st);
                    return;
                }
                // B3d1: the AST query_ast makes of the L2 reading is the query too.
                auto n = ir::l3::Query::view(doc->root_object());
                REQUIRE(n);
                const ast::QueryP via = query_ast(QueryRef::of_l2(n->idl_map_.borrow()));
                Diff dv;
                if (!dv.query(qa.get(), via.get())) {
                    broken.try_emplace("query_ast: " + dv.where, f.path().filename().string() + ": " + st);
                    return;
                }
                round++;
            };
            for (const auto& s: *parsed) {
                if (s) roots.stmt(*s);
            }
        }
    }
    std::string skips;
    for (const auto& [what, n]: skipped) skips += std::format("\n  {} x {}", n, what);
    for (const auto& [what, where]: broken) UNSCOPED_INFO(what << "\n    " << where.substr(0, 400));
    CHECK(broken.empty());
    CHECK(round > 5000);
    WARN(std::format("sql l2 B3b: {} queries, {} read back as themselves; not held:{}", queries, round, skips));
}

// The forms L2 holds and L3 does not: a column by its name, x.*, a parameter by number,
// DEFAULT, positions and parentheses.
TEST_CASE("sql l2: B1, L2's own forms", "[sql][l2]")
{
    auto parsed = parse_sql("UPDATE t SET a = DEFAULT, b = (s.t.c + $2) * (r).* WHERE x.* IS NOT NULL");
    REQUIRE(parsed);
    REQUIRE(parsed->size() == 1);
    const ast::Stmt& s = *(*parsed)[0];
    size_t n = 0;
    Roots roots;
    roots.on = [&](ExprRef e) {
        n++;
        auto t = l3::l2_of(e);
        REQUIRE(t);
        auto back = l3::l2_to_ast(t->root());
        REQUIRE(back);
        Diff d;
        INFO(d.where);
        CHECK(d.expr(e, *back));
        CHECK((*back)->pos() == e.pos());
    };
    roots.stmt(s);
    CHECK(n == 3);
    // DEFAULT an item of its own; a column by its name, not by attnum.
    const DmlRef u(s);   // B4d: an L2 statement
    auto t = l3::l2_of(*u.sets()[0].expr());
    REQUIRE(t);
    const l3::ir::Expr d = t->root();
    CHECK(d.get_if<l3::ir::DefaultExpr>());
    REQUIRE(u.where());
    auto w = l3::l2_of(*u.where());
    REQUIRE(w);
    const l3::ir::Expr root = w->root();
    auto is = root.get_if<l3::ir::Is>();
    REQUIRE(is);
    const l3::ir::Expr arg = is->arg();
    auto c = arg.get_if<l3::ir::ColName>();
    REQUIRE(c);
    CHECK(c->name() == "x");
    CHECK(c->star());
}

// B2a (docs/sql-binder-writ-design.md): an ExprRef is the binder's reading of an
// expression; its address is refused (the binder's maps key by id(), the expression's
// identity, not by the handle's place: "an ExprRef's identity is id(), not its address").
template <typename T>
concept addressable = requires(const T r) { &r; };

TEST_CASE("sql l2: B2a, ExprRef's identity", "[sql][l2]")
{
    static_assert(!addressable<ExprRef>);
    static_assert(addressable<const ast::Expr*>);
    auto parsed = parse_sql("SELECT a + 1");
    REQUIRE(parsed);
    const ExprRef r = statement_query(*(*parsed)[0])->items()[0].expr(), r2 = statement_query(*(*parsed)[0])->items()[0].expr();
    CHECK(r.is_l2());
    CHECK(r.id() == r2.id());
    CHECK(r == r2);
    CHECK(r.args()[0].text() == "a");
    CHECK(r.args()[1].id() == r2.args()[1].id());
    CHECK(r.args()[1].id() != r.id());
    size_t n = 0;
    for (ExprRef a: r.args()) n += a ? 1 : 0;
    CHECK(n == 2);
    CHECK_FALSE(ExprRef{});
}

// B2b: what the binder makes. A call made again keeps its DISTINCT, clauses and position
// and drops names; its operands are the statement's own nodes.
TEST_CASE("sql l2: B2b, the binder's expressions", "[sql][l2]")
{
    auto parsed = parse_sql("SELECT count(DISTINCT a) FILTER (WHERE b) FROM t");
    REQUIRE(parsed);
    const ExprRef e = statement_query(*(*parsed)[0])->items()[0].expr();
    ExprBuilder made;
    const ExprRef a = ExprRef(e).args()[0];
    const ExprRef c = made.with_call(e, "count", std::array{a});
    CHECK(c.op() == "count");
    CHECK(c.distinct());
    CHECK(c.filter() == ExprRef(e).filter());
    CHECK(c.pos() == e.pos());
    CHECK(c.arg_names().empty());
    CHECK(c.args()[0] == a);
    const ExprRef b = made.binary("=", a, made.literal(ast::Lit::integer, "1", 7), 5);
    CHECK(b.kind() == ast::EK::binary);
    CHECK(b.args()[0] == a);
    CHECK(b.args()[1].text() == "1");
    CHECK(b.pos() == 5);
    // held: the AST's containers hold it, owning nothing.
    CHECK(!ExprBuilder::held(a).doc());
    CHECK(ExprBuilder::held(a)->id() == a.id());
}

// B2c2a: ExprRef's two halves read alike. Every expression of the regression inputs that
// L2 holds as ExprRef reads it (no query, window, ORDER BY of an aggregate, SQL/JSON
// clause: B3's), written as L2 (l3::l2_of) and read as an L2 node, gives what its AST
// gives, accessor by accessor, its operands' too.

TEST_CASE("sql l2: B2c2a, ExprRef reads an L2 node as its AST", "[sql][l2]")
{
    static_assert(l2::code::Lit == ir::l3::Lit::idl_code && l2::code::Unary == ir::l3::Unary::idl_code &&
                  l2::code::Binary == ir::l3::Binary::idl_code && l2::code::Func == ir::l3::Func::idl_code &&
                  l2::code::Case == ir::l3::Case::idl_code && l2::code::Cast == ir::l3::Cast::idl_code &&
                  l2::code::Is == ir::l3::Is::idl_code && l2::code::Between == ir::l3::Between::idl_code &&
                  l2::code::InList == ir::l3::InList::idl_code && l2::code::Like == ir::l3::Like::idl_code &&
                  l2::code::Row == ir::l3::Row::idl_code && l2::code::Array == ir::l3::Array::idl_code &&
                  l2::code::Subscript == ir::l3::Subscript::idl_code && l2::code::AnyArray == ir::l3::AnyArray::idl_code &&
                  l2::code::Field == ir::l3::Field::idl_code && l2::code::Collate == ir::l3::Collate::idl_code &&
                  l2::code::Json == ir::l3::Json::idl_code && l2::code::SubLink == ir::l3::SubLink::idl_code &&
                  l2::code::ColName == ir::l3::ColName::idl_code && l2::code::ParamRef == ir::l3::ParamRef::idl_code &&
                  l2::code::DefaultExpr == ir::l3::DefaultExpr::idl_code,
                  "ExprRef's L2 codes are lib/ir/l3.logos's");
    size_t exprs = 0, alike = 0, not_plain = 0;
    std::map<std::string, std::string> broken;
    for (const auto& f: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (f.path().extension() != ".sql") continue;
        std::ifstream in(f.path());
        std::stringstream ss;
        ss << in.rdbuf();
        for (const auto& st: sql_corpus::statements(ss.str())) {
            auto parsed = parse_sql(st);
            if (!parsed) continue;
            Roots roots;
            roots.on = [&](ExprRef e) {
                exprs++;
                if (!plain(e)) not_plain++;   // B3f1: read alike too (a query, a window, SQL/JSON)
                auto t = l3::l2_of(e);
                if (!t) return;   // B1's law counts these
                const ir::l3::Expr root = t->root();
                Alike d;
                if (!d.expr(e, ExprRef::of_l2(root.idl_map().borrow()))) {
                    broken.try_emplace(d.where, f.path().filename().string() + ": " + st);
                    return;
                }
                alike++;
            };
            for (const auto& s: *parsed) {
                if (s) roots.stmt(*s);
            }
        }
    }
    for (const auto& [what, where]: broken) UNSCOPED_INFO(what << "\n    " << where.substr(0, 400));
    CHECK(broken.empty());
    CHECK(alike > 10000);
    WARN(std::format("sql l2 B2c2a: {} expressions, {} read alike, {} of them with a query, a window or SQL/JSON clauses", exprs, alike,
                     not_plain));
}

// B3b: the forms L2 holds for a query: a relation by its name (schema, ONLY, alias,
// column aliases), a target as written (`q.*`, an alias, `*`), a function in FROM by its
// name, places; the law's comparison sees a place moved.
TEST_CASE("sql l2: B3b, L2's query forms", "[sql][l2]")
{
    const std::string_view sql =
        "SELECT u.*, a AS x, * FROM ONLY s.t AS u (c) JOIN s.f(1) WITH ORDINALITY AS g ON true "
        "WHERE EXISTS (SELECT 1)";
    auto parsed = parse_sql(sql);
    REQUIRE(parsed);
    REQUIRE(parsed->size() == 1);
    const QueryH q_h = statement_query(*(*parsed)[0]);
    const ast::QueryP q_a = query_ast(*q_h);   // B6e3: its AST made of the L2 reading
    const ast::Query& q = *q_a;
    auto doc = l3::l2_of(*q_h);
    REQUIRE(doc);
    auto n = l3::ir::Query::view(doc->root_object());
    REQUIRE(n);
    CHECK(!n->targets());
    auto items = n->items();
    REQUIRE(items);
    REQUIRE(items->size() == 3);
    CHECK((*items)[0].star());
    CHECK((*items)[0].star_qual() == "u");
    CHECK((*items)[0].pos() == sql.find("u.*"));
    CHECK((*items)[1].alias() == "x");
    CHECK((*items)[2].star());
    CHECK(!(*items)[2].star_qual());
    CHECK(!n->pos());   // the statement's first byte: none written
    auto rs = n->ranges();
    REQUIRE(rs);
    REQUIRE(rs->size() == 1);
    const l3::ir::Range r0 = (*rs)[0];
    auto j = r0.get_if<l3::ir::JoinRange>();
    REQUIRE(j);
    const l3::ir::Range lhs = j->lhs();
    auto rel = lhs.get_if<l3::ir::RelName>();
    REQUIRE(rel);
    CHECK(rel->schema_name() == "s");
    CHECK(rel->name() == "t");
    CHECK(rel->only());
    CHECK(rel->alias() == "u");
    REQUIRE(rel->col_aliases());
    CHECK((*rel->col_aliases())[0].text() == "c");
    const l3::ir::Range rhs = j->rhs();
    auto fn = rhs.get_if<l3::ir::FuncRange>();
    REQUIRE(fn);
    CHECK(fn->schema_name() == "s");
    CHECK(fn->call().name() == "f");
    CHECK(fn->ordinality());
    CHECK(fn->cols().size() == 0);
    // The subquery under WHERE an L2 query too, its place kept.
    const l3::ir::Expr cond = *n->cond();
    auto ex = cond.get_if<l3::ir::SubLink>();
    REQUIRE(ex);
    CHECK(ex->query().items());

    // B3c: QueryRef reads the item itself.
    const QueryRef lq = QueryRef::of_l2(n->idl_map_.borrow());
    REQUIRE(lq.is_l2());
    CHECK(lq.items().size() == 3);
    CHECK(lq.items()[0].star_qual() == "u");
    CHECK(lq.items()[1].alias() == "x");
    CHECK(lq.items()[1].expr().kind() == EK::column);
    const RangeRef lj = lq.from()[0];
    CHECK(lj.kind() == ast::TableRef::K::join);
    CHECK(lj.left().schema() == "s");
    CHECK(lj.left().only());
    CHECK(lj.left().col_aliases().strings() == std::vector<std::string>{"c"});
    CHECK(lj.right().kind() == ast::TableRef::K::function);
    CHECK(lj.right().name() == "f");
    CHECK(lj.right().ordinality());
    CHECK(lj.right().args().size() == 1);
    CHECK(lq.where().kind() == EK::exists);
    CHECK(lq.where().query().is_l2());
    CHECK(lq.where().query().items().size() == 1);
    // The readings' comparison sees another query.
    auto other = parse_sql("SELECT u.*, a AS y, * FROM ONLY s.t AS u (c) JOIN s.f(1) WITH ORDINALITY AS g ON true WHERE EXISTS (SELECT 1)");
    REQUIRE(other);
    Alike al;
    CHECK(!al.query(statement_query(*(*other)[0]), lq));

    auto back = l3::l2_query_ast(*doc);
    REQUIRE(back);
    Diff d;
    INFO(d.where);
    CHECK(d.query(&q, back->get()));
    // A target's place moved: the comparison says so.
    auto moved_q = std::make_shared<ast::Query>(**back);   // B3e: a held query is immutable: a copy changed
    moved_q->items[1].pos++;
    Diff moved;
    CHECK(!moved.query(&q, moved_q.get()));
    CHECK(moved.where == "a target: alias, star or place");
}

// B3c: QueryRef's two halves read alike. Every query of the regression inputs L2 holds,
// written by l2_of and read as an L2 item (QueryRef::of_l2), gives its AST's accessors,
// its parts' (ranges, targets, WITH queries, windows, sort keys) and its expressions'
// subqueries, OVERs and ORDER BYs too; every node read an L2 item's.
TEST_CASE("sql l2: B3c, QueryRef reads an L2 query as its AST", "[sql][l2]")
{
    static_assert(l2::code::Query == ir::l3::Query::idl_code && l2::code::Item == ir::l3::Item::idl_code &&
                  l2::code::Cte == ir::l3::Cte::idl_code && l2::code::SortKey == ir::l3::SortKey::idl_code &&
                  l2::code::WindowDef == ir::l3::WindowDef::idl_code && l2::code::FrameBound == ir::l3::FrameBound::idl_code &&
                  l2::code::RelName == ir::l3::RelName::idl_code && l2::code::QueryRange == ir::l3::QueryRange::idl_code &&
                  l2::code::JoinRange == ir::l3::JoinRange::idl_code && l2::code::FuncRange == ir::l3::FuncRange::idl_code &&
                  l2::code::Name == ir::l3::Name::idl_code && l2::code::TypeRef == ir::l3::TypeRef::idl_code &&
                  l2::code::GroupingSet == ir::l3::GroupingSet::idl_code && l2::code::ColDefName == ir::l3::ColDefName::idl_code,
                  "QueryRef's L2 codes are lib/ir/l3.logos's");
    size_t queries = 0, alike = 0, nodes = 0;
    std::map<std::string, std::string> broken;
    for (const auto& f: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (f.path().extension() != ".sql") continue;
        std::ifstream in(f.path());
        std::stringstream ss;
        ss << in.rdbuf();
        for (const auto& st: sql_corpus::statements(ss.str())) {
            auto parsed = parse_sql(st);
            if (!parsed) continue;
            Roots roots;
            roots.on_query = [&](QueryRef q) {
                auto doc = l3::l2_of(q);
                if (!doc) return;   // B3b's law counts these
                queries++;
                auto n = ir::l3::Query::view(doc->root_object());
                REQUIRE(n);
                Alike d;
                const QueryRef b = QueryRef::of_l2(n->idl_map_.borrow());
                CHECK(b.is_l2());
                if (!d.query(q, b)) {
                    broken.try_emplace(d.where, f.path().filename().string() + ": " + st);
                    return;
                }
                nodes += d.nodes;
                alike++;
            };
            for (const auto& s: *parsed) {
                if (s) roots.stmt(*s);
            }
        }
    }
    for (const auto& [what, where]: broken) UNSCOPED_INFO(what << "\n    " << where.substr(0, 400));
    CHECK(broken.empty());
    CHECK(alike > 11000);
    WARN(std::format("sql l2 B3c: {} queries, {} read alike ({} expression nodes, every one an L2 item's)", queries, alike, nodes));
}

// B2c2c's law that read the parse's L2 expressions and queries as the AST parse's went with
// the AST parse (B2c4c2): B1's and B3b's laws read every one back from its copy.
// B3e: a query and a FROM item held are immutable; a maker changes its own (QueryM,
// TableRefM) or a copy.
template <typename H>
concept HasAst = requires(const H& h) { h.ast(); };   // B6e3: a query's handle reads L2 only

TEST_CASE("sql l2: B3e, a held query is not changed in place", "[sql][l2]")
{
    static_assert(!std::is_assignable_v<decltype((std::declval<const ast::QueryP&>()->locking)), bool>);
    static_assert(!std::is_assignable_v<decltype((std::declval<const ast::TableRefP&>()->lateral)), bool>);
    static_assert(std::is_assignable_v<decltype((std::declval<const ast::QueryM&>()->locking)), bool>);
    static_assert(!HasAst<QueryH>);   // B6e3: a QueryH is L2's: query_ast makes an AST of it
    static_assert(std::is_convertible_v<ast::QueryM, ast::QueryP> && !std::is_convertible_v<ast::QueryP, ast::QueryM>);
    SUCCEED();
}

// B2c2c: `?` numbered at the script's end by its place, written into its L2 item.
TEST_CASE("sql l2: B2c2c, a question mark parameter numbered in its item", "[sql][l2]")
{
    auto parsed = parse_sql("SELECT ? + 1, $3, ? FROM t WHERE a = ?");
    REQUIRE(parsed);
    const QueryH q_h = statement_query(*(*parsed)[0]);
    const ast::QueryP q_a = query_ast(*q_h);
    const ast::Query& q = *q_a;
    const ExprRef sum = *q.items[0].expr;
    REQUIRE(sum.is_l2());
    CHECK(sum.args()[0].kind() == EK::param);
    CHECK(sum.args()[0].param() == 1);
    CHECK(q.items[1].expr->param() == 3);
    CHECK(q.items[2].expr->param() == 2);
    CHECK(q.where->args()[1].param() == 3);
}

// B2c3a: ExprBuilder makes through the one L2 writer: an L2 item over L2 operands (its own
// or the statement's), an AST node over an AST operand; its copies keep their operands.
TEST_CASE("sql l2: B2c3a, the binder's expressions as L2 items", "[sql][l2]")
{
    ExprBuilder b;
    const ExprRef one = b.literal(ast::Lit::integer, "1", 7);
    const ExprRef col = b.column("t", "a", 9);
    REQUIRE(one.is_l2());
    REQUIRE(col.is_l2());
    const ExprRef sum = b.binary("+", col, one, 8);
    REQUIRE(sum.is_l2());
    CHECK(sum.op() == "+");
    CHECK(sum.pos() == 8);
    CHECK(sum.args()[0] == col);
    CHECK(sum.args()[1] == one);
    auto parsed = parse_sql("SELECT x * 2 FROM t");
    REQUIRE(parsed);
    const ExprRef stmt = statement_query(*(*parsed)[0])->items()[0].expr();
    REQUIRE(stmt.is_l2());
    const ExprRef cast = b.cast(stmt, ast::TypeName{.name = "numeric"}, 3);
    REQUIRE(cast.is_l2());   // over the statement's item
    CHECK(cast.args()[0] == stmt);
    CHECK(cast.type().name == "numeric");
    const ExprRef again = b.with_args(sum, std::array{one, col});
    REQUIRE(again.is_l2());
    CHECK(again.op() == "+");
    CHECK(again.args()[0] == one);
    CHECK(!(again == sum));
}

// B2c3b: an ExprH is read, not changed: no implicit AST of it, no pointer to one (the
// deleted members' messages say what to use instead).
static_assert(!std::is_convertible_v<const ExprH&, const ast::ExprP&>);
template <typename H>
concept PointerOf = requires(const H& h) { h.get(); };
static_assert(!PointerOf<ExprH>);

// B2c3b: an edit makes a new tree: the old one as it was, its unchanged subtrees shared,
// an L2 tree's too.
TEST_CASE("sql l2: B2c3b, an edit makes a new tree", "[sql][l2]")
{
    auto parsed = parse_sql("SELECT f(a, b + 1, c) FROM t");
    REQUIRE(parsed);
    const ExprH e = ExprH::l2((*parsed)[0]->item.doc, statement_query(*(*parsed)[0])->items()[0].expr());
    REQUIRE(e->is_l2());
    const std::string before = expr_sql_text(*e);
    const ExprH r = renamed_column(e, "b", "z");
    CHECK(expr_sql_text(*e) == before);
    CHECK(expr_sql_text(*r) == "f(a, (z + 1), c)");
    CHECK(!(r->id() == e->id()));
    CHECK(r->args()[0] == e->args()[0]);   // a: shared
    CHECK(r->args()[2] == e->args()[2]);   // c: shared
    CHECK(!(r->args()[1] == e->args()[1]));
    CHECK(r->args()[1].args()[1] == e->args()[1].args()[1]);   // 1: shared
    const ExprH same = renamed_column(e, "nothing", "z");
    CHECK(same->id() == e->id());
    const ExprH q = unqualified(renamed_column(e, "a", "t.x"));
    CHECK(expr_sql_text(*q) == "f(\"t.x\", (b + 1), c)");
    auto qualified = parse_sql("SELECT t.a + t.b FROM t");
    REQUIRE(qualified);
    const ExprH qe = ExprH::l2((*qualified)[0]->item.doc, statement_query(*(*qualified)[0])->items()[0].expr());
    CHECK(expr_sql_text(*unqualified(qe)) == "(a + b)");
    CHECK(expr_sql_text(*qe) == "(t.a + t.b)");
}

// B2c3d: a maker's node over another document's items keeps that document (the operands'
// handles gone); a borrowed operand (no document) only a borrowing writer takes.
TEST_CASE("sql l2: B2c3d, an item keeps its operands' documents", "[sql][l2]")
{
    ExprH sum;
    ExprRef col;
    {
        ast::Expr c;
        c.kind = EK::column;
        c.text = "x";
        const ExprH a = make_node(std::move(c));
        ast::Expr one;
        one.kind = EK::literal;
        one.lit = ast::Lit::integer;
        one.text = "1";
        const ExprH b = make_node(std::move(one));
        REQUIRE(a->is_l2());
        REQUIRE(b->is_l2());
        ast::Expr e;
        e.kind = EK::binary;
        e.op = "+";
        e.args = {a, b};
        sum = make_node(std::move(e));
        col = *a;
    }
    REQUIRE(sum->is_l2());
    CHECK(sum->args()[0] == col);
    CHECK(sum->args()[0].text() == "x");
    CHECK(sum->args()[1].text() == "1");
    auto parsed = parse_sql("SELECT y FROM t");
    REQUIRE(parsed);
    const ExprRef y = statement_query(*(*parsed)[0])->items()[0].expr();
    REQUIRE(y.is_l2());
    ast::Expr neg;
    neg.kind = EK::unary;
    neg.op = "-";
    neg.args = {borrowed(y)};
    // B2c4c2: borrowed, not kept: copied into the node's document.
    const ExprH copied = make_node(ast::Expr(neg));
    REQUIRE(copied->is_l2());
    CHECK(copied->args()[0].text() == "y");
    CHECK(copied->args()[0].id() != y.id());
    L2Writer borrowing(true);
    const ExprH taken = borrowing.finish(std::move(neg));
    REQUIRE(taken->is_l2());
    CHECK(taken->args()[0].id() == y.id());
}

// B3a: the binder reads a query through QueryRef and its family; a reference is a view,
// so its identity is the node's id(), never its own address (the deleted operator&'s
// messages say so).
template <typename R>
concept Addressable = requires(const R& r) { &r; };
static_assert(!Addressable<QueryRef>);
static_assert(!Addressable<RangeRef>);
static_assert(!Addressable<ItemRef>);
static_assert(!Addressable<CteRef>);
static_assert(!Addressable<SortRef>);

TEST_CASE("sql l2: B3a, QueryRef reads a query's L2 item", "[sql][l2]")
{
    auto parsed = parse_sql(
        "WITH RECURSIVE w(n) AS (SELECT 1) "
        "SELECT DISTINCT ON (a) t.*, a AS x FROM s.t AS u(a, b) JOIN v USING (k), f(1, y => 2) WITH ORDINALITY "
        "WHERE a > 1 GROUP BY a HAVING count(*) > 0 ORDER BY 2 DESC NULLS LAST LIMIT 3 OFFSET 4");
    REQUIRE(parsed);
    const QueryH a_h = statement_query(*(*parsed)[0]);
    const QueryRef q = *a_h;
    REQUIRE(q.is_l2());
    // B6e3: the AST query_ast makes of it holds its expressions' handles.
    const ast::QueryP a_p = query_ast(q);
    const ast::Query& a = *a_p;
    CHECK(q.recursive());
    REQUIRE(q.with().size() == 1);
    CHECK(q.with()[0].name() == "w");
    CHECK(q.with()[0].cols().strings() == std::vector<std::string>{"n"});
    REQUIRE(q.distinct_on().size() == 1);
    CHECK(q.distinct_on()[0].id() == a.distinct_on[0]->id());
    REQUIRE(q.items().size() == 2);
    CHECK(q.items()[0].star());
    CHECK(q.items()[0].star_qual() == "t");
    CHECK(q.items()[1].alias() == "x");
    CHECK(q.items()[1].expr().id() == a.items[1].expr->id());
    REQUIRE(q.from().size() == 2);
    const RangeRef j = q.from()[0];
    CHECK(j.kind() == ast::TableRef::K::join);
    CHECK(j.using_cols().strings() == std::vector<std::string>{"k"});
    const RangeRef u = j.left();
    CHECK(u.schema() == "s");
    CHECK(u.name() == "t");
    CHECK(u.alias() == "u");
    CHECK(u.col_aliases().strings() == std::vector<std::string>{"a", "b"});
    CHECK(j.right().name() == "v");
    const RangeRef f = q.from()[1];
    CHECK(f.kind() == ast::TableRef::K::function);
    CHECK(f.ordinality());
    CHECK(f.args().size() == 2);
    CHECK(f.arg_names().strings() == a.from[1]->arg_names);
    CHECK(q.where().id() == a.where->id());
    CHECK(q.group().size() == 1);
    CHECK(q.having().id() == a.having->id());
    REQUIRE(q.order().size() == 1);
    CHECK(q.order()[0].desc());
    CHECK(q.order()[0].nulls() == a.order[0].nulls);
    CHECK(q.order()[0].expr().id() == a.order[0].expr->id());
    CHECK(q.limit().id() == a.limit->id());
    CHECK(q.offset().id() == a.offset->id());
}

// B2c4d: an ExprRef reads an L2 node only: an ast::Expr is a writer's input, not read
// (the deleted constructor's message says to finish it with a writer).
static_assert(!std::is_constructible_v<ExprRef, const ast::Expr&>);
static_assert(!std::is_convertible_v<const ast::Expr&, ExprRef>);

// B4a: the session reads a DML statement through DmlRef and its family, views as
// QueryRef's (the deleted operator&'s messages say so). B4d: the parse's statement read is
// an L2 item.
static_assert(!Addressable<DmlRef>);
static_assert(!Addressable<ConflictRef>);
static_assert(!Addressable<WhenRef>);
static_assert(!Addressable<SetRef>);

TEST_CASE("sql l2: B4a, DmlRef reads a DML statement", "[sql][l2]")
{
    auto parsed = parse_sql(
        "WITH w AS (SELECT 1) INSERT INTO s.t AS x (a, b.f, c[1]) OVERRIDING USER VALUE VALUES (1, 2, 3) "
        "ON CONFLICT (a) WHERE a > 0 DO UPDATE SET b = excluded.b WHERE x.a < 9 RETURNING a, *;"
        "UPDATE ONLY t SET a = 1, b = DEFAULT FROM u WHERE t.k = u.k;"
        "MERGE INTO t USING u ON t.k = u.k WHEN MATCHED AND u.d THEN DELETE "
        "WHEN NOT MATCHED THEN INSERT (k, v) VALUES (u.k, DEFAULT)");
    REQUIRE(parsed);
    REQUIRE(parsed->size() == 3);
    const DmlRef ins(*(*parsed)[0]);
    CHECK(ins.kind() == ast::SK::insert);
    CHECK(ins.schema() == "s");
    CHECK(ins.name() == "t");
    CHECK(ins.alias() == "x");
    CHECK(ins.name_pos() > 0);
    CHECK(ins.cols().strings() == std::vector<std::string>{"a", "b", "c"});
    REQUIRE(ins.col_pos().size() == 3);
    CHECK(ins.col_pos().at_or_none(3) == 0);
    CHECK(ins.col_fields()[1].strings() == std::vector<std::string>{"f"});
    CHECK(ins.col_subs()[2].size() == 1);
    CHECK(ins.overriding() == 'u');
    CHECK(ins.query().is_values());
    CHECK(ins.with().size() == 1);
    CHECK(ins.with()[0].name() == "w");
    const ConflictRef oc = ins.on_conflict();
    REQUIRE(oc);
    CHECK(oc.cols().strings() == std::vector<std::string>{"a"});
    CHECK(oc.index_where());
    CHECK(oc.update());
    CHECK(oc.infers());
    REQUIRE(oc.sets().size() == 1);
    const auto [n, e] = oc.sets()[0];
    CHECK(n == "b");
    CHECK(e->kind() == ast::EK::column);
    CHECK(e->qual() == "excluded");
    CHECK(oc.where());
    REQUIRE(ins.returning().size() == 2);
    CHECK(ins.returning()[1].star());

    const DmlRef upd(*(*parsed)[1]);
    CHECK(upd.kind() == ast::SK::update);
    CHECK(upd.only());
    CHECK(!upd.on_conflict());
    REQUIRE(upd.sets().size() == 2);
    CHECK(upd.sets()[1].name() == "b");
    CHECK(upd.sets()[1].expr()->kind() == ast::EK::default_);
    CHECK(upd.set_pos().size() == 2);
    REQUIRE(upd.from().size() == 1);
    CHECK(upd.from()[0].name() == "u");
    CHECK(upd.where()->kind() == ast::EK::binary);

    const DmlRef mrg(*(*parsed)[2]);
    CHECK(mrg.kind() == ast::SK::merge);
    REQUIRE(mrg.merge_whens().size() == 2);
    const WhenRef d = mrg.merge_whens()[0], i = mrg.merge_whens()[1];
    CHECK(d.match() == 'm');
    CHECK(d.action() == 'd');
    CHECK(d.cond());
    CHECK(i.match() == 't');
    CHECK(i.action() == 'i');
    CHECK(i.cols().strings() == std::vector<std::string>{"k", "v"});
    REQUIRE(i.values().size() == 2);
    CHECK(i.values()[1].kind() == ast::EK::default_);
    CHECK(mrg.where());
}

// B4b: every DML statement of the regression inputs, written as L2 (L2Writer::dml, deep)
// and read as an L2 item (DmlRef::of_l2), reads as itself: its target, columns, SET
// items, FROM, WHERE, ON CONFLICT, RETURNING, WHEN clauses and WITH (a data-modifying
// query's statement too), their places; every expression node an L2 item's. B4c: so does
// the writer's input dml_value makes of the L2 reading. B4d: the parse's statement is an
// L2 item (its AST's DML fields none), the law's copy a deep writer's of it.
TEST_CASE("sql l2: B4b, every DML statement of the regression inputs reads back from L2 as itself", "[sql][l2]")
{
    static_assert(l2::code::Insert == ir::l3::Insert::idl_code && l2::code::Update == ir::l3::Update::idl_code &&
                  l2::code::Delete == ir::l3::Delete::idl_code && l2::code::Merge == ir::l3::Merge::idl_code &&
                  l2::code::MergeWhen == ir::l3::MergeWhen::idl_code && l2::code::OnConflict == ir::l3::OnConflict::idl_code &&
                  l2::code::SetItem == ir::l3::SetItem::idl_code && l2::code::Names == ir::l3::Names::idl_code,
                  "DmlRef's L2 codes are lib/ir/l3.logos's");
    size_t stmts = 0, round = 0, nodes = 0;
    std::map<int, size_t> kinds;
    std::map<std::string, std::string> broken;
    for (const auto& f: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (f.path().extension() != ".sql") continue;
        std::ifstream in(f.path());
        std::stringstream ss;
        ss << in.rdbuf();
        for (const auto& st: sql_corpus::statements(ss.str())) {
            auto parsed = parse_sql(st);
            if (!parsed) continue;
            for (const auto& s: *parsed) {
                if (!s || !(s->kind == ast::SK::insert || s->kind == ast::SK::update || s->kind == ast::SK::delete_ || s->kind == ast::SK::merge)) continue;
                stmts++;
                // B4d: the parse's statement is an L2 item, its AST's DML fields none.
                if (!s->item || !DmlRef(*s).is_l2()) {
                    broken.try_emplace("held as an AST", f.path().filename().string() + ": " + st);
                    continue;
                }
                auto w = L2Writer::deep(L2Writer::fresh(256));
                REQUIRE(w.document());
                auto m = w.dml(*s);
                if (!m) {
                    broken.try_emplace("not written", f.path().filename().string() + ": " + st);
                    continue;
                }
                const DmlRef b = DmlRef::of_l2(m->idl_map().borrow());
                CHECK(b.is_l2());
                Alike d;
                if (!d.dml(*s, b)) {
                    broken.try_emplace(d.where, f.path().filename().string() + ": " + st);
                    continue;
                }
                // B4c: the writer's input made of the L2 reading (a maker's) is the statement too
                // (B6e3: written again, a draft is not read).
                const auto v = dml_value(b);
                auto w2 = L2Writer::deep(L2Writer::fresh(256));
                REQUIRE(w2.document());
                auto m2 = w2.dml(*v);
                Alike dv;
                if (!m2 || !dv.dml(*s, DmlRef::of_l2(m2->idl_map().borrow()))) {
                    broken.try_emplace("dml_value: " + dv.where, f.path().filename().string() + ": " + st);
                    continue;
                }
                kinds[int(s->kind)]++;
                nodes += d.nodes;
                round++;
            }
        }
    }
    for (const auto& [what, where]: broken) UNSCOPED_INFO(what << "\n    " << where.substr(0, 400));
    CHECK(broken.empty());
    CHECK(round > 3000);
    WARN(std::format("sql l2 B4b: {} DML statements, {} read back as themselves ({} INSERT, {} UPDATE, {} DELETE, {} MERGE; {} expression nodes, "
                     "every one an L2 item's)",
                     stmts, round, kinds[int(ast::SK::insert)], kinds[int(ast::SK::update)], kinds[int(ast::SK::delete_)], kinds[int(ast::SK::merge)],
                     nodes));
}

// B4b: L2's DML forms read directly: ON CONFLICT's keys (a column's none, `holes`), a SET
// item as a pair, a WHEN clause, a data-modifying WITH query's statement; a difference is
// told.
TEST_CASE("sql l2: B4b, L2's DML forms", "[sql][l2]")
{
    auto parsed = parse_sql(
        "WITH d AS (DELETE FROM u WHERE k < 0 RETURNING *) INSERT INTO t (a, b) SELECT k, v FROM d "
        "ON CONFLICT (a, lower(b), c) DO UPDATE SET b = excluded.b;"
        "MERGE INTO t USING u ON t.k = u.k WHEN MATCHED THEN UPDATE SET v = u.v WHEN NOT MATCHED BY SOURCE THEN DELETE;"
        "UPDATE t SET a = 2");
    REQUIRE(parsed);
    REQUIRE(parsed->size() == 3);
    auto w = L2Writer::deep(L2Writer::fresh(256));
    auto ins = w.dml(*(*parsed)[0]);
    REQUIRE(ins);
    const DmlRef i = DmlRef::of_l2(ins->idl_map().borrow());
    REQUIRE(i.is_l2());
    CHECK(i.kind() == ast::SK::insert);
    CHECK(i.cols().strings() == std::vector<std::string>{"a", "b"});
    REQUIRE(i.with().size() == 1);
    const DmlRef del = i.with()[0].stmt();
    REQUIRE(del);
    CHECK(del.is_l2());
    CHECK(del.kind() == ast::SK::delete_);
    CHECK(del.name() == "u");
    CHECK(del.returning()[0].star());
    const ConflictRef oc = i.on_conflict();
    REQUIRE(oc);
    REQUIRE(oc.exprs().size() == 3);
    CHECK(!oc.exprs()[0]);
    CHECK(oc.exprs()[1].kind() == ast::EK::func);
    CHECK(!oc.exprs()[2]);
    const auto [n, e] = oc.sets()[0];
    CHECK(n == "b");
    CHECK(e->qual() == "excluded");
    CHECK(e->is_l2());
    CHECK(!e.doc());   // borrowed: the statement's document keeps it

    auto mrg = w.dml(*(*parsed)[1]);
    REQUIRE(mrg);
    const DmlRef m = DmlRef::of_l2(mrg->idl_map().borrow());
    CHECK(m.kind() == ast::SK::merge);
    REQUIRE(m.merge_whens().size() == 2);
    CHECK(m.merge_whens()[0].action() == 'u');
    CHECK(m.merge_whens()[0].sets()[0].name() == "v");
    CHECK(m.merge_whens()[1].match() == 's');
    CHECK(m.from()[0].name() == "u");

    Alike same;
    CHECK(same.dml(*(*parsed)[0], i));
    Alike other;
    auto upd = w.dml(*(*parsed)[2]);
    REQUIRE(upd);
    CHECK(!other.dml(*(*parsed)[1], DmlRef::of_l2(upd->idl_map().borrow())));
    CHECK(other.where.find("read as kind") != std::string::npos);
}

// B4e: COPY is an L2 item (lib/ir/l3.logos's Copy), the parse's always; CopyRef reads it,
// its options through CopyOptRef (views: the deleted operator&'s messages say so).
static_assert(!Addressable<CopyRef>);
static_assert(!Addressable<CopyOptRef>);

// M4 B6b: a statement holds its kind, text, place and item; its families' fields are a
// draft's (the parse's, a maker's), gone at its seal.
template <typename S>
concept HasFamilyFields = requires(const S& s) { s.name; s.schema; s.cols; s.where; s.columns; s.alter_op; };
static_assert(!HasFamilyFields<ast::Stmt>, "a statement's families' fields are in its item (B6b)");
static_assert(HasFamilyFields<ast::Draft>);

TEST_CASE("sql l2: B4e, COPY an L2 item", "[sql][l2]")
{
    auto parsed = parse_sql("COPY s.t (a, b) FROM STDIN WITH (FORMAT csv, FORCE_NULL (a, b), HEADER) WHERE a > 1;\n"
                            "COPY (SELECT 1) TO PROGRAM 'cat' WITH CSV DELIMITER ';';\n"
                            "COPY t TO '/tmp/x' (FORCE_QUOTE *, freeze 1)");
    if (!parsed) FAIL(sql_message(parsed.error()));
    REQUIRE(parsed->size() == 3);
    const ast::Stmt& s0 = *(*parsed)[0];
    REQUIRE(s0.item);
    CHECK(s0.item.m.schema_type_code() == ir::l3::Copy::idl_code);
    const CopyRef a(s0);
    CHECK(a.from());
    CHECK(a.stdio());
    CHECK(!a.program());
    CHECK(a.schema() == "s");
    CHECK(a.name() == "t");
    CHECK(a.cols().strings() == std::vector<std::string>{"a", "b"});
    REQUIRE(a.where());
    CHECK(a.where()->kind() == ast::EK::binary);
    CHECK(a.where_pos() == ast::Pos(s0.text.find("WHERE")));
    CHECK(!a.program_stdio_pos());
    CHECK(!inner_of(s0));
    REQUIRE(a.opts().size() == 3);
    CHECK(a.opts()[0].name() == "format");
    CHECK(a.opts()[0].arg() == CopyArg::word);
    CHECK(a.opts()[0].value() == "csv");
    CHECK(a.opts()[1].name() == "force_null");
    CHECK(a.opts()[1].arg() == CopyArg::list);
    CHECK(a.opts()[1].list().strings() == std::vector<std::string>{"a", "b"});
    CHECK(a.opts()[2].arg() == CopyArg::none);
    CHECK(a.opts()[2].pos() == ast::Pos(s0.text.find("HEADER")));

    const ast::Stmt& s1 = *(*parsed)[1];
    const CopyRef b(s1);
    CHECK(!b.from());
    CHECK(b.program());
    CHECK(b.file() == "cat");
    CHECK(b.name().empty());
    REQUIRE(inner_of(s1));
    CHECK(inner_of(s1)->kind == ast::SK::select);   // B6d: the item's
    REQUIRE(b.program_stdio_pos());
    REQUIRE(b.opts().size() == 2);
    CHECK(b.opts()[0].name() == "format");
    CHECK(b.opts()[0].arg() == CopyArg::string);
    CHECK(b.opts()[1].name() == "delimiter");
    CHECK(b.opts()[1].value() == ";");

    const CopyRef c(*(*parsed)[2]);
    CHECK(c.file() == "/tmp/x");
    REQUIRE(c.opts().size() == 2);
    CHECK(c.opts()[0].arg() == CopyArg::star);
    CHECK(c.opts()[1].arg() == CopyArg::number);
    CHECK(c.opts()[1].value() == "1");
}

// B5a: a session's small statement is a Utility item (lib/ir/l3.logos), the parse's always,
// its AST's fields of that form none; UtilRef reads it.
static_assert(!Addressable<UtilRef>);

TEST_CASE("sql l2: B5a, every small statement of the regression inputs a Utility item", "[sql][l2]")
{
    static_assert(l2::code::Utility == ir::l3::Utility::idl_code, "UtilRef's L2 code is lib/ir/l3.logos's");
    size_t stmts = 0;
    std::map<int, size_t> kinds;
    std::map<std::string, std::string> broken;
    for (const auto& f: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (f.path().extension() != ".sql") continue;
        std::ifstream in(f.path());
        std::stringstream ss;
        ss << in.rdbuf();
        for (const auto& st: sql_corpus::statements(ss.str())) {
            auto parsed = parse_sql(st);
            if (!parsed) continue;
            for (const auto& s: *parsed) {
                if (!s || !is_utility(s->kind)) continue;
                stmts++;
                kinds[int(s->kind)]++;
                if (!s->item || s->item.m.schema_type_code() != l2::code::Utility) {
                    broken.try_emplace("not an item", f.path().filename().string() + ": " + st);
                    continue;
                }
            }
        }
    }
    std::string bad;
    for (const auto& [why, st]: broken) bad += "\n  " + why + ": " + st.substr(0, 200);
    INFO("broken:" << bad);
    CHECK(broken.empty());
    CHECK(stmts > 1000);
    CHECK(kinds.size() >= 20);
    WARN("sql l2 B5a: " << stmts << " small statements of " << kinds.size() << " kinds, every one a Utility item");
}

TEST_CASE("sql l2: B5a, UtilRef reads a small statement", "[sql][l2]")
{
    auto parsed = parse_sql("SET LOCAL search_path TO a, b;\n"
                            "PREPARE q(int, text) AS SELECT $1, $2;\n"
                            "EXECUTE q(1, 'x');\n"
                            "DECLARE c BINARY SCROLL CURSOR WITH HOLD FOR SELECT 1;\n"
                            "MOVE BACKWARD 3 IN c;\n"
                            "TRUNCATE ONLY s.t, u RESTART IDENTITY CASCADE;\n"
                            "CALL p(1);\n"
                            "SAVEPOINT sp");
    if (!parsed) FAIL(sql_message(parsed.error()));
    REQUIRE(parsed->size() == 8);
    const UtilRef set(*(*parsed)[0]);
    CHECK(set.name() == "search_path");
    CHECK(set.local());
    CHECK(set.values().strings() == std::vector<std::string>{"a", "b"});
    const ast::Stmt& ps = *(*parsed)[1];
    const UtilRef prep(ps);
    CHECK(prep.name() == "q");
    REQUIRE(prep.types().size() == 2);
    CHECK(prep.types()[0].name == "int");
    CHECK(prep.types()[1].name == "text");
    REQUIRE(inner_of(ps));
    CHECK(inner_of(ps)->kind == ast::SK::select);
    const UtilRef ex(*(*parsed)[2]);
    CHECK(ex.name() == "q");
    REQUIRE(ex.args().size() == 2);
    CHECK(ex.args()[0].kind() == ast::EK::literal);
    const UtilRef dc(*(*parsed)[3]);
    CHECK(dc.name() == "c");
    CHECK(dc.cursor().binary);
    CHECK(dc.cursor().hold);
    CHECK(dc.cursor().scroll == 1);
    const UtilRef mv(*(*parsed)[4]);
    CHECK(mv.name() == "c");
    CHECK(mv.fetch().move);
    CHECK(mv.fetch().dir == "backward");
    CHECK(mv.fetch().count == 3);
    const UtilRef tr(*(*parsed)[5]);
    CHECK(tr.names().strings() == std::vector<std::string>{"t", "u"});
    CHECK(tr.schemas().strings() == std::vector<std::string>{"s", ""});
    CHECK(tr.only_names().at_or_none(0) != 0);
    CHECK(tr.only_names().at_or_none(1) == 0);
    CHECK(tr.restart_identity());
    CHECK(tr.cascade());
    const UtilRef call(*(*parsed)[6]);
    REQUIRE(call.call());
    CHECK(call.call()->kind() == ast::EK::func);
    CHECK(UtilRef(*(*parsed)[7]).name() == "sp");
}

// B5b: a statement on objects by name is a Named item (lib/ir/l3.logos); NamedRef reads it.
static_assert(!Addressable<NamedRef>);

TEST_CASE("sql l2: B5b, every statement on objects by name of the regression inputs a Named item", "[sql][l2]")
{
    static_assert(l2::code::Named == ir::l3::Named::idl_code, "NamedRef's L2 code is lib/ir/l3.logos's");
    size_t stmts = 0;
    std::map<int, size_t> kinds;
    std::map<std::string, std::string> broken;
    std::function<void(const ast::Stmt&, const std::string&)> check = [&](const ast::Stmt& s, const std::string& where) {
        for (const auto& m: statements_of(s)) {   // B6d
            if (m) check(*m, where);   // CREATE SCHEMA's elements
        }
        if (!is_named(s.kind)) return;
        stmts++;
        kinds[int(s.kind)]++;
        if (!s.item || s.item.m.schema_type_code() != l2::code::Named) {
            broken.try_emplace("not an item", where);
            return;
        }
    };
    for (const auto& f: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (f.path().extension() != ".sql") continue;
        std::ifstream in(f.path());
        std::stringstream ss;
        ss << in.rdbuf();
        for (const auto& st: sql_corpus::statements(ss.str())) {
            auto parsed = parse_sql(st);
            if (!parsed) continue;
            for (const auto& s: *parsed) {
                if (s) check(*s, f.path().filename().string() + ": " + st);
            }
        }
    }
    std::string bad;
    for (const auto& [why, st]: broken) bad += "\n  " + why + ": " + st.substr(0, 200);
    INFO("broken:" << bad);
    CHECK(broken.empty());
    CHECK(stmts > 1000);
    CHECK(kinds.size() >= 15);
    WARN("sql l2 B5b: " << stmts << " statements on objects by name of " << kinds.size() << " kinds, every one a Named item");
}

TEST_CASE("sql l2: B5b, NamedRef reads a statement on objects by name", "[sql][l2]")
{
    auto parsed = parse_sql("CREATE TEMP SEQUENCE IF NOT EXISTS s.q AS int INCREMENT BY -2 NO MAXVALUE OWNED BY t.c;\n"
                            "DROP TABLE IF EXISTS a, s.b CASCADE;\n"
                            "ALTER SEQUENCE q RENAME TO r;\n"
                            "CREATE DATABASE d WITH OWNER = bob CONNECTION LIMIT = 5;\n"
                            "ALTER INDEX s.i SET (fillfactor = 70);\n"
                            "CREATE COLLATION c (provider = icu, locale = 'und-u-ks-level2', deterministic = false);\n"
                            "ALTER TABLE t OWNER TO bob");
    if (!parsed) FAIL(sql_message(parsed.error()));
    REQUIRE(parsed->size() == 7);
    const NamedRef q(*(*parsed)[0]);
    CHECK(q.schema() == "s");
    CHECK(q.name() == "q");
    CHECK(q.temp());
    CHECK(q.if_not_exists());
    const auto seq = q.seq();
    REQUIRE(seq.size() == 4);
    CHECK(seq[0].name == "as");
    CHECK(seq[0].type.name == "int");   // as written
    CHECK(seq[1].value == "-2");
    CHECK(seq[2].no);
    CHECK(seq[3].names == std::vector<std::string>{"t", "c"});
    const NamedRef d(*(*parsed)[1]);
    CHECK(d.names().strings() == std::vector<std::string>{"a", "b"});
    CHECK(d.schemas().strings() == std::vector<std::string>{"", "s"});
    CHECK(d.if_exists());
    CHECK(d.cascade());
    const NamedRef r(*(*parsed)[2]);
    CHECK(r.name() == "q");
    CHECK(r.target() == "r");
    const NamedRef db(*(*parsed)[3]);
    CHECK(db.name() == "d");
    const auto opts = db.db_opts();
    REQUIRE(opts.size() == 2);
    CHECK(opts[0].name == "owner");
    CHECK(opts[0].value == "bob");
    CHECK(opts[1].value == "5");
    const NamedRef ix(*(*parsed)[4]);
    CHECK(ix.object_kind() == "index");
    CHECK(ix.alter_op() == "set");
    CHECK(ix.reloptions() == std::vector<std::pair<std::string, std::string>>{{"fillfactor", "70"}});
    const NamedRef c(*(*parsed)[5]);
    CHECK(collation_of_stmt(c).provider == 'i');
    CHECK(!collation_of_stmt(c).deterministic);
    const NamedRef o(*(*parsed)[6]);
    CHECK(o.object_kind() == "table");
    CHECK(o.target() == "bob");
}

// B5c: a role's or a grant's statement is a Grant item (lib/ir/l3.logos); GrantRef reads it.
static_assert(!Addressable<GrantRef>);

TEST_CASE("sql l2: B5c, every role and grant statement of the regression inputs a Grant item", "[sql][l2]")
{
    static_assert(l2::code::Grant == ir::l3::Grant::idl_code, "GrantRef's L2 code is lib/ir/l3.logos's");
    size_t stmts = 0;
    std::map<int, size_t> kinds;
    std::map<std::string, std::string> broken;
    std::function<void(const ast::Stmt&, const std::string&)> check = [&](const ast::Stmt& s, const std::string& where) {
        for (const auto& m: statements_of(s)) check(*m, where);   // B6d: CREATE SCHEMA's elements, ALTER DEFAULT PRIVILEGES' GRANT
        if (!is_grant(s.kind)) return;
        stmts++;
        kinds[int(s.kind)]++;
        if (!s.item || s.item.m.schema_type_code() != l2::code::Grant) {
            broken.try_emplace("not an item", where);
            return;
        }
    };
    for (const auto& f: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (f.path().extension() != ".sql") continue;
        std::ifstream in(f.path());
        std::stringstream ss;
        ss << in.rdbuf();
        for (const auto& st: sql_corpus::statements(ss.str())) {
            auto parsed = parse_sql(st);
            if (!parsed) continue;
            for (const auto& s: *parsed) {
                if (s) check(*s, f.path().filename().string() + ": " + st);
            }
        }
    }
    std::string bad;
    for (const auto& [why, st]: broken) bad += "\n  " + why + ": " + st.substr(0, 200);
    INFO("broken:" << bad);
    CHECK(broken.empty());
    CHECK(stmts > 500);
    CHECK(kinds.size() == 10);
    WARN("sql l2 B5c: " << stmts << " role and grant statements of " << kinds.size() << " kinds, every one a Grant item");
}

TEST_CASE("sql l2: B5c, GrantRef reads a role's and a grant's statement", "[sql][l2]")
{
    auto parsed = parse_sql("CREATE ROLE r LOGIN PASSWORD 'x' IN ROLE a, b;\n"
                            "GRANT SELECT (c1, c2), UPDATE ON s.t, u TO r, PUBLIC WITH GRANT OPTION;\n"
                            "REVOKE GRANT OPTION FOR EXECUTE ON FUNCTION s.f(int, VARIADIC text[]) FROM r CASCADE;\n"
                            "GRANT a TO r WITH ADMIN OPTION GRANTED BY b;\n"
                            "ALTER DEFAULT PRIVILEGES FOR ROLE a IN SCHEMA s GRANT INSERT ON TABLES TO r;\n"
                            "DROP ROLE IF EXISTS r, q");
    if (!parsed) FAIL(sql_message(parsed.error()));
    REQUIRE(parsed->size() == 6);
    const GrantRef cr(*(*parsed)[0]);
    CHECK(cr.name() == "r");
    CHECK(cr.object_kind() == "role");
    const auto ro = cr.role_opts();
    REQUIRE(ro.size() == 3);
    CHECK(ro[1].value == "x");
    CHECK(ro[2].roles == std::vector<std::string>{"a", "b"});
    const GrantRef g(*(*parsed)[1]);
    const auto ps = g.privs();
    REQUIRE(ps.size() == 2);
    CHECK(ps[0].cols == std::vector<std::string>{"c1", "c2"});
    CHECK(g.names().strings() == std::vector<std::string>{"t", "u"});
    CHECK(g.schemas().strings() == std::vector<std::string>{"s", ""});
    CHECK(g.values().size() == 2);
    CHECK(g.grant_option());
    const GrantRef rv(*(*parsed)[2]);
    CHECK(rv.alter_op() == "grant option");
    CHECK(rv.cascade());
    const auto fs = rv.fn_refs();
    REQUIRE(fs.size() == 1);
    CHECK(fs[0].schema == "s");
    CHECK(fs[0].name == "f");
    REQUIRE(fs[0].args.size() == 2);
    CHECK(fs[0].args[1].mode == 'v');
    CHECK(fs[0].args[1].type.name == "text[]");
    const GrantRef gr(*(*parsed)[3]);
    CHECK(gr.names().strings() == std::vector<std::string>{"a"});
    CHECK(gr.target() == "b");
    const ast::Stmt& dp = *(*parsed)[4];
    CHECK(GrantRef(dp).names().strings() == std::vector<std::string>{"a"});
    CHECK(GrantRef(dp).schemas().strings() == std::vector<std::string>{"s"});
    REQUIRE(inner_of(dp));
    CHECK(GrantRef(*inner_of(dp)).object_kind() == "tables");
    const GrantRef dr(*(*parsed)[5]);
    CHECK(dr.if_exists());
    CHECK(dr.names().size() == 2);
}

// B5d: a type's or a domain's statement is a TypeDef item (lib/ir/l3.logos); TypeDefRef reads it.
static_assert(!Addressable<TypeDefRef>);

TEST_CASE("sql l2: B5d, every type and domain statement of the regression inputs a TypeDef item", "[sql][l2]")
{
    static_assert(l2::code::TypeDef == ir::l3::TypeDef::idl_code, "TypeDefRef's L2 code is lib/ir/l3.logos's");
    size_t stmts = 0, columns = 0, checks = 0;
    std::map<std::string, size_t> kinds;
    std::map<std::string, std::string> broken;
    std::function<void(const ast::Stmt&, const std::string&)> check = [&](const ast::Stmt& s, const std::string& where) {
        for (const auto& m: statements_of(s)) {   // B6d
            if (m) check(*m, where);   // ALTER TYPE's further commands
        }
        if (!is_type_def(s.kind)) return;
        stmts++;
        if (!s.item || s.item.m.schema_type_code() != l2::code::TypeDef) {
            broken.try_emplace("not an item", where);
            return;
        }
        const TypeDefRef d(s);
        kinds[std::string(d.object_kind())]++;
        columns += d.columns().size();
        checks += d.checks().size();
    };
    for (const auto& f: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (f.path().extension() != ".sql") continue;
        std::ifstream in(f.path());
        std::stringstream ss;
        ss << in.rdbuf();
        for (const auto& st: sql_corpus::statements(ss.str())) {
            auto parsed = parse_sql(st);
            if (!parsed) continue;
            for (const auto& s: *parsed) {
                if (s) check(*s, f.path().filename().string() + ": " + st);
            }
        }
    }
    std::string bad;
    for (const auto& [why, st]: broken) bad += "\n  " + why + ": " + st.substr(0, 200);
    INFO("broken:" << bad);
    CHECK(broken.empty());
    CHECK(stmts > 300);
    CHECK(columns > 100);
    CHECK(checks > 20);
    WARN("sql l2 B5d: " << stmts << " type and domain statements (" << kinds.size() << " object kinds, " << columns << " columns, "
                        << checks << " checks), every one a TypeDef item");
}

TEST_CASE("sql l2: B5d, TypeDefRef reads a type's and a domain's statement", "[sql][l2]")
{
    auto parsed = parse_sql("CREATE TYPE s.mood AS ENUM ('sad', 'ok');\n"
                            "CREATE TYPE pt AS (x float8, y numeric(10, 2) COLLATE \"C\");\n"
                            "CREATE DOMAIN pos AS int NOT NULL DEFAULT 1 CONSTRAINT p CHECK (VALUE > 0);\n"
                            "ALTER TYPE pt ADD ATTRIBUTE z int, DROP ATTRIBUTE IF EXISTS x;\n"
                            "ALTER DOMAIN pos ADD CONSTRAINT q CHECK (VALUE < 9) NOT VALID;\n"
                            "DROP DOMAIN IF EXISTS pos, s.d CASCADE");
    if (!parsed) FAIL(sql_message(parsed.error()));
    REQUIRE(parsed->size() == 6);
    const TypeDefRef e(*(*parsed)[0]);
    CHECK(e.schema() == "s");
    CHECK(e.name() == "mood");
    CHECK(e.object_kind() == "enum");
    CHECK(e.values().strings() == std::vector<std::string>{"sad", "ok"});
    const TypeDefRef c(*(*parsed)[1]);
    const auto cs = c.columns();
    REQUIRE(cs.size() == 2);
    CHECK(cs[1].name == "y");
    CHECK(cs[1].type.m1 == 10);
    CHECK(cs[1].type.m2 == 2);
    CHECK(cs[1].type.collation == "C");
    const TypeDefRef d(*(*parsed)[2]);
    CHECK(d.object_kind() == "domain");
    const auto dc = d.columns();
    REQUIRE(dc.size() == 1);
    CHECK(dc[0].not_null);
    REQUIRE(dc[0].default_);
    CHECK(dc[0].default_.ref().kind() == ast::EK::literal);
    const auto ck = d.checks();
    REQUIRE(ck.size() == 1);
    CHECK(ck[0].name == "p");
    REQUIRE(ck[0].expr);
    CHECK(ck[0].expr.ref().kind() == ast::EK::binary);
    const ast::Stmt& at = *(*parsed)[3];
    CHECK(TypeDefRef(at).alter_op() == "add_attribute");
    CHECK(TypeDefRef(at).column() == "z");
    const auto at_more = statements_of(at);   // B6d
    REQUIRE(at_more.size() == 1);
    CHECK(TypeDefRef(*at_more[0]).alter_op() == "drop_attribute");
    CHECK(TypeDefRef(*at_more[0]).if_exists());
    const TypeDefRef ad(*(*parsed)[4]);
    CHECK(ad.alter_op() == "add");
    CHECK(ad.not_valid());
    CHECK(ad.checks().at(0).name == "q");
    const TypeDefRef dd(*(*parsed)[5]);
    CHECK(dd.names().strings() == std::vector<std::string>{"pos", "d"});
    CHECK(dd.if_exists());
    CHECK(dd.cascade());
}

// B5e1: a trigger's, a policy's, a COMMENT's statement is an Attached item; AttachedRef reads it.
static_assert(!Addressable<AttachedRef>);

TEST_CASE("sql l2: B5e1, every trigger, policy and COMMENT statement of the regression inputs an Attached item", "[sql][l2]")
{
    static_assert(l2::code::Attached == ir::l3::Attached::idl_code, "AttachedRef's L2 code is lib/ir/l3.logos's");
    size_t stmts = 0, whens = 0;
    std::map<int, size_t> kinds;
    std::map<std::string, std::string> broken;
    std::function<void(const ast::Stmt&, const std::string&)> check = [&](const ast::Stmt& s, const std::string& where) {
        for (const auto& m: statements_of(s)) {   // B6d
            if (m) check(*m, where);   // CREATE SCHEMA's CREATE TRIGGER
        }
        if (!is_attached(s.kind)) return;
        stmts++;
        kinds[int(s.kind)]++;
        if (!s.item || s.item.m.schema_type_code() != l2::code::Attached) {
            broken.try_emplace("not an item", where);
            return;
        }
        const AttachedRef a(s);
        if (s.kind == ast::SK::create_trigger && (!a.has_trig() || a.trig().fn_name.empty())) broken.try_emplace("no trigger", where);
        if (s.kind == ast::SK::create_trigger && a.trig().when) whens++;
        if (s.kind == ast::SK::policy && !a.has_policy()) broken.try_emplace("no policy", where);
    };
    for (const auto& f: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (f.path().extension() != ".sql") continue;
        std::ifstream in(f.path());
        std::stringstream ss;
        ss << in.rdbuf();
        for (const auto& st: sql_corpus::statements(ss.str())) {
            auto parsed = parse_sql(st);
            if (!parsed) continue;
            for (const auto& s: *parsed) {
                if (s) check(*s, f.path().filename().string() + ": " + st);
            }
        }
    }
    std::string bad;
    for (const auto& [why, st]: broken) bad += "\n  " + why + ": " + st.substr(0, 200);
    INFO("broken:" << bad);
    CHECK(broken.empty());
    CHECK(stmts > 300);
    CHECK(kinds.size() == 5);
    CHECK(whens > 5);
    WARN("sql l2 B5e1: " << stmts << " trigger, policy and COMMENT statements (" << whens << " WHENs), every one an Attached item");
}

TEST_CASE("sql l2: B5e1, AttachedRef reads a trigger's, a policy's and a COMMENT's statement", "[sql][l2]")
{
    auto parsed = parse_sql("CREATE OR REPLACE TRIGGER tr BEFORE INSERT OR UPDATE OF a, b ON s.t FOR EACH ROW WHEN (NEW.a > 0) "
                            "EXECUTE FUNCTION s.f('x', 2);\n"
                            "CREATE POLICY p ON t AS RESTRICTIVE FOR SELECT TO r, PUBLIC USING (a = current_user) WITH CHECK (true);\n"
                            "DROP POLICY IF EXISTS p ON t CASCADE;\n"
                            "COMMENT ON FUNCTION s.f(int) IS 'hello';\n"
                            "ALTER TRIGGER tr ON t RENAME TO tr2");
    if (!parsed) FAIL(sql_message(parsed.error()));
    REQUIRE(parsed->size() == 5);
    const AttachedRef tr(*(*parsed)[0]);
    CHECK(tr.or_replace());
    CHECK(tr.schema() == "s");
    CHECK(tr.name() == "t");
    const auto d = tr.trig();
    CHECK(d.name == "tr");
    CHECK(d.timing == 'b');
    CHECK(d.row);
    CHECK(d.update_cols == std::vector<std::string>{"a", "b"});
    REQUIRE(d.when);
    CHECK(d.when.ref().kind() == ast::EK::binary);
    CHECK(d.when_text == "NEW.a > 0");
    CHECK(d.fn_schema == "s");
    CHECK(d.fn_name == "f");
    CHECK(d.args == std::vector<std::string>{"x", "2"});
    const AttachedRef po(*(*parsed)[1]);
    CHECK(po.alter_op() == "create");
    const auto pd = po.policy();
    CHECK(pd.name == "p");
    CHECK(pd.permissive == std::optional<bool>(false));
    CHECK(pd.cmd == 'r');
    REQUIRE(pd.roles);
    CHECK(pd.roles->size() == 2);
    REQUIRE(pd.using_);
    REQUIRE(pd.check);
    const AttachedRef dp(*(*parsed)[2]);
    CHECK(dp.alter_op() == "drop");
    CHECK(dp.if_exists());
    CHECK(dp.cascade());
    CHECK(!dp.policy().roles);
    const AttachedRef cm(*(*parsed)[3]);
    CHECK(cm.object_kind() == "function");
    CHECK(cm.values().strings() == std::vector<std::string>{"hello"});
    const auto fs = cm.fn_refs();
    REQUIRE(fs.size() == 1);
    CHECK(fs[0].name == "f");
    REQUIRE(fs[0].args.size() == 1);
    CHECK(fs[0].args[0].type.name == "int");
    const AttachedRef at(*(*parsed)[4]);
    CHECK(at.column() == "tr");
    CHECK(at.target() == "tr2");
}

// B5e2: a function's or a procedure's statement is a Routine item; RoutineRef reads it.
static_assert(!Addressable<RoutineRef>);

TEST_CASE("sql l2: B5e2, every function, procedure and DO statement of the regression inputs a Routine item", "[sql][l2]")
{
    static_assert(l2::code::Routine == ir::l3::Routine::idl_code, "RoutineRef's L2 code is lib/ir/l3.logos's");
    size_t stmts = 0, atomic = 0, defaults = 0;
    std::map<int, size_t> kinds;
    std::map<std::string, std::string> broken;
    std::function<void(const ast::Stmt&, const std::string&)> check = [&](const ast::Stmt& s, const std::string& where) {
        if (!is_routine(s.kind)) return;
        stmts++;
        kinds[int(s.kind)]++;
        if (!s.item || s.item.m.schema_type_code() != l2::code::Routine) {
            broken.try_emplace("not an item", where);
            return;
        }
        const RoutineRef r(s);
        if ((s.kind == ast::SK::create_function || s.kind == ast::SK::do_block) && !r.has_fn()) broken.try_emplace("no definition", where);
        const auto d = r.fn();
        if (d.has_atomic) {
            atomic++;
            for (const auto& x: d.atomic) {
                // BEGIN ATOMIC's DML sealed as the parse's others (B4d).
                if (x && (x->kind == ast::SK::insert || x->kind == ast::SK::update || x->kind == ast::SK::delete_) && !x->item) {
                    broken.try_emplace("an atomic statement not sealed", where);
                }
            }
        }
        for (const auto& a: d.args) defaults += a.def ? 1 : 0;
    };
    for (const auto& f: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (f.path().extension() != ".sql") continue;
        std::ifstream in(f.path());
        std::stringstream ss;
        ss << in.rdbuf();
        for (const auto& st: sql_corpus::statements(ss.str())) {
            auto parsed = parse_sql(st);
            if (!parsed) continue;
            for (const auto& s: *parsed) {
                if (s) check(*s, f.path().filename().string() + ": " + st);
            }
        }
    }
    std::string bad;
    for (const auto& [why, st]: broken) bad += "\n  " + why + ": " + st.substr(0, 200);
    INFO("broken:" << bad);
    CHECK(broken.empty());
    CHECK(stmts > 1000);
    CHECK(kinds.size() == 4);
    CHECK(atomic >= 1);
    CHECK(defaults > 5);
    WARN("sql l2 B5e2: " << stmts << " function, procedure and DO statements (" << atomic << " BEGIN ATOMIC, " << defaults
                         << " DEFAULTs), every one a Routine item");
}

TEST_CASE("sql l2: B5e2, RoutineRef reads a function's and a procedure's statement", "[sql][l2]")
{
    auto parsed = parse_sql("CREATE OR REPLACE FUNCTION s.f(a int, OUT b text, c int DEFAULT 2 + 3) RETURNS SETOF record "
                            "LANGUAGE sql STABLE STRICT COST 2.5 ROWS 10 SET search_path = a, b SET work_mem FROM CURRENT AS 'SELECT 1';\n"
                            "CREATE PROCEDURE p() BEGIN ATOMIC INSERT INTO t VALUES (1); SELECT 2; END;\n"
                            "ALTER FUNCTION f(int) RENAME TO g;\n"
                            "DROP PROCEDURE IF EXISTS p, q(int) CASCADE;\n"
                            "DO $$ BEGIN NULL; END $$");
    if (!parsed) FAIL(sql_message(parsed.error()));
    REQUIRE(parsed->size() == 5);
    const RoutineRef f(*(*parsed)[0]);
    CHECK(f.or_replace());
    CHECK(f.schema() == "s");
    CHECK(f.name() == "f");
    CHECK(f.fn_kind() == 'f');
    const auto d = f.fn();
    REQUIRE(d.args.size() == 3);
    CHECK(d.args[1].mode == 'o');
    REQUIRE(d.args[2].def);
    CHECK(d.args[2].def.ref().kind() == ast::EK::binary);
    CHECK(d.setof);
    CHECK(d.ret.name == "record");
    CHECK(d.language == "sql");
    CHECK(d.volatility == 's');
    CHECK(d.strict == std::optional<bool>(true));
    CHECK(d.cost == std::optional<double>(2.5));
    CHECK(d.rows == std::optional<double>(10));
    REQUIRE(d.set.size() == 2);
    CHECK(d.set[1].second == std::optional<std::string>("\x01current"));   // the lowering's marker, as it spells it
    CHECK(d.as == std::vector<std::string>{"SELECT 1"});
    const ast::Stmt& ps = *(*parsed)[1];
    CHECK(RoutineRef(ps).fn_kind() == 'p');
    const auto pd = RoutineRef(ps).fn();
    CHECK(pd.has_atomic);
    REQUIRE(pd.atomic.size() == 2);
    CHECK(pd.atomic[0]->kind == ast::SK::insert);
    CHECK(pd.atomic[0]->item);
    const RoutineRef a(*(*parsed)[2]);
    CHECK(a.alter_op() == "rename");
    CHECK(a.target() == "g");
    REQUIRE(a.fn_refs().size() == 1);
    const RoutineRef dp(*(*parsed)[3]);
    CHECK(dp.object_kind() == "procedure");
    CHECK(dp.if_exists());
    CHECK(dp.cascade());
    const auto rs = dp.fn_refs();
    REQUIRE(rs.size() == 2);
    CHECK(!rs[0].has_args);
    CHECK(rs[1].has_args);
    const RoutineRef db(*(*parsed)[4]);
    CHECK(db.fn().language == "plpgsql");
}

// B5f: CREATE INDEX is an IndexStmt item; IndexRef reads it.
static_assert(!Addressable<IndexRef>);

TEST_CASE("sql l2: B5f, every CREATE INDEX of the regression inputs an IndexStmt item", "[sql][l2]")
{
    static_assert(l2::code::IndexStmt == ir::l3::IndexStmt::idl_code, "IndexRef's L2 code is lib/ir/l3.logos's");
    size_t stmts = 0, exprs = 0, partial = 0;
    std::map<std::string, std::string> broken;
    std::function<void(const ast::Stmt&, const std::string&)> check = [&](const ast::Stmt& s, const std::string& where) {
        for (const auto& m: statements_of(s)) {   // B6d
            if (m) check(*m, where);   // CREATE SCHEMA's CREATE INDEX
        }
        if (s.kind != ast::SK::create_index) return;
        stmts++;
        if (!s.item || s.item.m.schema_type_code() != l2::code::IndexStmt) {
            broken.try_emplace("not an item", where);
            return;
        }
        const IndexRef ix(s);
        const auto es = ix.index_exprs();
        for (const auto& e: es) exprs += e ? 1 : 0;
        partial += ix.where() ? 1 : 0;
    };
    for (const auto& f: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (f.path().extension() != ".sql") continue;
        std::ifstream in(f.path());
        std::stringstream ss;
        ss << in.rdbuf();
        for (const auto& st: sql_corpus::statements(ss.str())) {
            auto parsed = parse_sql(st);
            if (!parsed) continue;
            for (const auto& s: *parsed) {
                if (s) check(*s, f.path().filename().string() + ": " + st);
            }
        }
    }
    std::string bad;
    for (const auto& [why, st]: broken) bad += "\n  " + why + ": " + st.substr(0, 200);
    INFO("broken:" << bad);
    CHECK(broken.empty());
    CHECK(stmts > 300);
    CHECK(exprs > 20);
    CHECK(partial > 10);
    WARN("sql l2 B5f: " << stmts << " CREATE INDEX (" << exprs << " key expressions, " << partial << " partial), every one an IndexStmt item");
}

TEST_CASE("sql l2: B5f, IndexRef reads a CREATE INDEX", "[sql][l2]")
{
    auto parsed = parse_sql("CREATE UNIQUE INDEX CONCURRENTLY IF NOT EXISTS i ON ONLY s.t USING btree (a DESC NULLS FIRST, lower(b), "
                            "c text_pattern_ops) INCLUDE (d) NULLS NOT DISTINCT WITH (fillfactor = 70) WHERE a > 0;\n"
                            "CREATE INDEX g ON t USING gist (x gist_trgm_ops(siglen = 32))");
    if (!parsed) FAIL(sql_message(parsed.error()));
    REQUIRE(parsed->size() == 2);
    const IndexRef ix(*(*parsed)[0]);
    CHECK(ix.name() == "i");
    CHECK(ix.table_schema() == "s");
    CHECK(ix.table() == "t");
    CHECK(ix.unique());
    CHECK(ix.concurrently());
    CHECK(ix.if_not_exists());
    CHECK(ix.only());
    CHECK(ix.nulls_not_distinct());
    CHECK(ix.object_kind() == "btree");
    const auto es = ix.index_exprs();
    REQUIRE(es.size() == 3);
    CHECK(!es[0]);
    REQUIRE(es[1]);
    CHECK(es[1].ref().kind() == ast::EK::func);
    CHECK(!es[2]);
    CHECK(ix.cols().strings().at(0) == "a");
    CHECK(ix.opclasses().strings() == std::vector<std::string>{"", "", "text_pattern_ops"});
    CHECK(ix.index_options().at(0) == 3);   // DESC, NULLS FIRST
    CHECK(ix.index_include() == std::vector<std::string>{"d"});
    CHECK(ix.reloptions() == std::vector<std::pair<std::string, std::string>>{{"fillfactor", "70"}});
    REQUIRE(ix.where());
    CHECK(ix.where().ref().kind() == ast::EK::binary);
    const IndexRef g(*(*parsed)[1]);
    CHECK(g.object_kind() == "gist");
    const auto ps = g.opclass_params();
    REQUIRE(ps.size() == 1);
    CHECK(ps[0] == std::vector<std::pair<std::string, std::string>>{{"siglen", "32"}});
}

// B5g1: CREATE VIEW is a ViewStmt item (its query the Stmt's until B6); ViewRef reads it.
static_assert(!Addressable<ViewRef>);

TEST_CASE("sql l2: B5g1, every CREATE VIEW of the regression inputs a ViewStmt item", "[sql][l2]")
{
    static_assert(l2::code::ViewStmt == ir::l3::ViewStmt::idl_code, "ViewRef's L2 code is lib/ir/l3.logos's");
    size_t stmts = 0, options = 0;
    std::map<std::string, std::string> broken;
    std::function<void(const ast::Stmt&, const std::string&, std::string_view)> check = [&](const ast::Stmt& s, const std::string& where,
                                                                                            std::string_view text) {
        for (const auto& m: statements_of(s)) {   // B6d
            if (m) check(*m, where, {});   // CREATE SCHEMA's CREATE VIEW
        }
        if (s.kind != ast::SK::create_view) return;
        stmts++;
        if (!s.item || s.item.m.schema_type_code() != l2::code::ViewStmt) {
            broken.try_emplace("not an item", where);
            return;
        }
        const ViewRef v(s);
        options += v.reloptions().empty() ? 0 : 1;
        if (v.name().empty() || !statement_query(s)) broken.try_emplace("no name or query", where);
        if (!text.empty() && !(v.query_at() < v.query_end() && v.query_end() <= text.size())) {
            broken.try_emplace("its query's offsets outside its text", where);
        }
    };
    for (const auto& f: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (f.path().extension() != ".sql") continue;
        std::ifstream in(f.path());
        std::stringstream ss;
        ss << in.rdbuf();
        for (const auto& st: sql_corpus::statements(ss.str())) {
            auto parsed = parse_sql(st);
            if (!parsed) continue;
            for (const auto& s: *parsed) {
                if (s) check(*s, f.path().filename().string() + ": " + st, parsed->size() == 1 ? std::string_view(st) : std::string_view());
            }
        }
    }
    std::string bad;
    for (const auto& [why, st]: broken) bad += "\n  " + why + ": " + st.substr(0, 200);
    INFO("broken:" << bad);
    CHECK(broken.empty());
    CHECK(stmts > 200);
    CHECK(options > 5);
    WARN("sql l2 B5g1: " << stmts << " CREATE VIEW (" << options << " with options), every one a ViewStmt item");
}

TEST_CASE("sql l2: B5g1, ViewRef reads a CREATE VIEW", "[sql][l2]")
{
    const std::string sql = "CREATE OR REPLACE TEMP VIEW s.v (a, b) WITH (security_barrier) AS SELECT 1, 2 WITH LOCAL CHECK OPTION";
    auto parsed = parse_sql(sql);
    if (!parsed) FAIL(sql_message(parsed.error()));
    REQUIRE(parsed->size() == 1);
    const ViewRef v(*(*parsed)[0]);
    CHECK(v.name() == "v");
    CHECK(v.schema() == "s");
    CHECK(v.or_replace());
    CHECK(v.temp());
    CHECK(v.cols() == std::vector<std::string>{"a", "b"});
    CHECK(v.reloptions() == std::vector<std::pair<std::string, std::string>>{{"security_barrier", ""}, {"check_option", "local"}});
    CHECK(sql.substr(v.query_at(), v.query_end() - v.query_at()) == "SELECT 1, 2");
    CHECK(v.name_pos() > 0);
    REQUIRE(statement_query(*(*parsed)[0]));
}

// B5g2: CREATE TABLE (AS, PARTITION OF, MATERIALIZED VIEW) is a TableStmt item (its query the
// Stmt's until B6); CreateTableRef reads it.
static_assert(!Addressable<CreateTableRef>);

TEST_CASE("sql l2: B5g2, every CREATE TABLE of the regression inputs a TableStmt item", "[sql][l2]")
{
    static_assert(l2::code::TableStmt == ir::l3::TableStmt::idl_code, "CreateTableRef's L2 code is lib/ir/l3.logos's");
    size_t stmts = 0, columns = 0, keys = 0, fkeys = 0, checks = 0, likes = 0, partitions = 0, partitioned = 0, as = 0;
    std::map<std::string, std::string> broken;
    std::function<void(const ast::Stmt&, const std::string&)> check = [&](const ast::Stmt& s, const std::string& where) {
        for (const auto& m: statements_of(s)) {   // B6d
            if (m) check(*m, where);   // CREATE SCHEMA's CREATE TABLE
        }
        if (s.kind != ast::SK::create_table) return;
        stmts++;
        if (!s.item || s.item.m.schema_type_code() != l2::code::TableStmt) {
            broken.try_emplace("not an item", where);
            return;
        }
        const CreateTableRef t(s);
        const auto cs = t.columns();
        columns += cs.size();
        keys += t.unique_keys().size();
        fkeys += t.fkeys().size();
        checks += t.checks().size();
        likes += t.likes().size();
        partitioned += t.part_spec() ? 1 : 0;
        as += statement_query(s) || !t.exec_name().empty() ? 1 : 0;
        if (const auto b = t.part_bound()) {
            partitions++;
            if (!t.has_part_bound() || t.part_parent().empty()) broken.try_emplace("a bound without its parent", where);
            if (b->kind == 'h' && b->hash.size() != b->hash_text.size()) broken.try_emplace("a hash bound's texts", where);
        }
        if (t.unique_keys().size() != t.key_names().size() || t.unique_keys().size() != t.key_includes().size()) {
            broken.try_emplace("keys, names and INCLUDEs not parallel", where);
        }
        for (const auto& c: cs) {
            if (c.name.empty()) broken.try_emplace("a column without its name", where);
        }
    };
    for (const auto& f: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (f.path().extension() != ".sql") continue;
        std::ifstream in(f.path());
        std::stringstream ss;
        ss << in.rdbuf();
        for (const auto& st: sql_corpus::statements(ss.str())) {
            auto parsed = parse_sql(st);
            if (!parsed) continue;
            for (const auto& s: *parsed) {
                if (s) check(*s, f.path().filename().string() + ": " + st);
            }
        }
    }
    std::string bad;
    for (const auto& [why, st]: broken) bad += "\n  " + why + ": " + st.substr(0, 200);
    INFO("broken:" << bad);
    CHECK(broken.empty());
    CHECK(stmts > 1000);
    CHECK(fkeys > 20);
    CHECK(likes > 5);
    CHECK(partitions > 50);
    CHECK(as > 20);
    WARN("sql l2 B5g2: " << stmts << " CREATE TABLE (" << columns << " columns, " << keys << " keys, " << fkeys << " foreign keys, " << checks
                         << " checks, " << likes << " LIKEs, " << partitioned << " partitioned, " << partitions << " partitions, " << as
                         << " AS), every one a TableStmt item");
}

TEST_CASE("sql l2: B5g2, CreateTableRef reads a CREATE TABLE", "[sql][l2]")
{
    auto parsed = parse_sql("CREATE TEMP TABLE IF NOT EXISTS s.t (a int PRIMARY KEY, b text DEFAULT 'x' NOT NULL, "
                            "c int REFERENCES p (id) ON DELETE CASCADE DEFERRABLE, LIKE l INCLUDING DEFAULTS, "
                            "CONSTRAINT u UNIQUE (b) INCLUDE (c), CHECK (a > 0)) PARTITION BY RANGE (a, lower(b)) "
                            "WITH (fillfactor = 70) ON COMMIT DELETE ROWS;\n"
                            "CREATE TABLE q PARTITION OF t FOR VALUES FROM (1, MINVALUE) TO (10, MAXVALUE);\n"
                            "CREATE TABLE h PARTITION OF t FOR VALUES WITH (MODULUS 4, REMAINDER 1);\n"
                            "CREATE UNLOGGED TABLE x (k, v) AS SELECT 1, 2 WITH NO DATA;\n"
                            "CREATE MATERIALIZED VIEW m AS SELECT 1;\n"
                            "CREATE TABLE e AS EXECUTE pq(1, 'a')");
    if (!parsed) FAIL(sql_message(parsed.error()));
    REQUIRE(parsed->size() == 6);
    const CreateTableRef t(*(*parsed)[0]);
    CHECK(t.name() == "t");
    CHECK(t.schema() == "s");
    CHECK(t.temp());
    CHECK(t.if_not_exists());
    CHECK(t.on_commit() == 'd');
    CHECK(t.name_pos() > 0);
    const auto cs = t.columns();
    REQUIRE(cs.size() == 3);
    CHECK(cs[0].primary);
    CHECK(cs[1].not_null);
    REQUIRE(cs[1].default_);
    CHECK(t.has_pk());
    CHECK(t.unique_keys() == std::vector<std::vector<std::string>>{{"a"}, {"b"}});
    CHECK(t.key_names() == std::vector<std::string>{"", "u"});
    CHECK(t.key_includes() == std::vector<std::vector<std::string>>{{}, {"c"}});
    const auto fs = t.fkeys();
    REQUIRE(fs.size() == 1);
    CHECK(fs[0].cols == std::vector<std::string>{"c"});
    CHECK(fs[0].table == "p");
    CHECK(fs[0].parent_cols == std::vector<std::string>{"id"});
    CHECK(fs[0].on_delete == 'c');
    CHECK(fs[0].on_update == 'a');
    CHECK(fs[0].match == 's');
    CHECK(fs[0].deferrable);
    const auto ls = t.likes();
    REQUIRE(ls.size() == 1);
    CHECK(ls[0].name == "l");
    CHECK(ls[0].at == 3);
    CHECK(ls[0].including == ast::LikeDefaults);
    REQUIRE(t.checks().size() == 1);
    CHECK(t.checks()[0].expr);
    const auto ps = t.part_spec();
    REQUIRE(ps);
    CHECK(ps->strategy == "range");
    REQUIRE(ps->keys.size() == 2);
    CHECK(ps->keys[0].col == "a");
    CHECK(ps->keys[1].expr);
    CHECK(t.reloptions() == std::vector<std::pair<std::string, std::string>>{{"fillfactor", "70"}});
    CHECK(!t.has_part_bound());

    const CreateTableRef q(*(*parsed)[1]);
    CHECK(q.part_parent() == "t");
    CHECK(q.part_parent_pos() > 0);
    const auto qb = q.part_bound();
    REQUIRE(qb);
    CHECK(qb->kind == 'r');
    CHECK(qb->lower.size() == 2);
    CHECK(qb->upper.size() == 2);

    const auto hb = CreateTableRef(*(*parsed)[2]).part_bound();
    REQUIRE(hb);
    CHECK(hb->kind == 'h');
    REQUIRE(hb->hash.size() == 2);
    CHECK(hb->hash[0].first == "modulus");
    CHECK(hb->hash[0].second.first == 4);
    CHECK(hb->hash_text == std::vector<std::string>{"4", "1"});

    const CreateTableRef x(*(*parsed)[3]);
    CHECK(x.unlogged());
    CHECK(x.no_data());
    CHECK(x.names() == std::vector<std::string>{"k", "v"});
    CHECK(statement_query(*(*parsed)[3]));
    CHECK(CreateTableRef(*(*parsed)[4]).matview());
    const CreateTableRef e(*(*parsed)[5]);
    CHECK(e.exec_name() == "pq");
    CHECK(e.args().size() == 2);
}

// B5g3: an ALTER TABLE action is an AlterStmt item (several: the first's `more` the rest);
// AlterRef reads it.
static_assert(!Addressable<AlterRef>);

TEST_CASE("sql l2: B5g3, every ALTER TABLE action of the regression inputs an AlterStmt item", "[sql][l2]")
{
    static_assert(l2::code::AlterStmt == ir::l3::AlterStmt::idl_code, "AlterRef's L2 code is lib/ir/l3.logos's");
    size_t actions = 0, several = 0;
    std::map<std::string, size_t> ops;
    std::map<std::string, std::string> broken;
    std::function<void(const ast::Stmt&, const std::string&)> check = [&](const ast::Stmt& s, const std::string& where) {
        for (const auto& m: statements_of(s)) {   // B6d
            if (m) check(*m, where);   // the other actions, CREATE SCHEMA's
        }
        if (s.kind != ast::SK::alter_table) return;
        actions++;
        if (!s.item || s.item.m.schema_type_code() != l2::code::AlterStmt) {
            broken.try_emplace("not an item", where);
            return;
        }
        const AlterRef a(s);
        ops[std::string(a.alter_op())]++;
        if (a.alter_op().empty() || a.name().empty()) broken.try_emplace("no action or table", where);
        if (!statements_of(s).empty()) {
            several++;
            if (a.alter_text().empty()) broken.try_emplace("several actions, no text of each", where);
        }
        if (a.unique_keys().size() != a.key_names().size()) broken.try_emplace("keys and names not parallel", where);
        if ((a.alter_op() == "type") != (a.columns().size() == 1 && !a.column().empty() && a.alter_op() == "type")) {
            broken.try_emplace("ALTER COLUMN TYPE without its column", where);
        }
    };
    for (const auto& f: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (f.path().extension() != ".sql") continue;
        std::ifstream in(f.path());
        std::stringstream ss;
        ss << in.rdbuf();
        for (const auto& st: sql_corpus::statements(ss.str())) {
            auto parsed = parse_sql(st);
            if (!parsed) continue;
            for (const auto& s: *parsed) {
                if (s) check(*s, f.path().filename().string() + ": " + st);
            }
        }
    }
    std::string bad;
    for (const auto& [why, st]: broken) bad += "\n  " + why + ": " + st.substr(0, 200);
    INFO("broken:" << bad);
    CHECK(broken.empty());
    CHECK(actions > 1000);
    CHECK(ops.size() > 20);
    std::string kinds;
    for (const auto& [k, n]: ops) kinds += std::format(" {}:{}", k, n);
    WARN("sql l2 B5g3: " << actions << " ALTER TABLE actions (" << several << " heads of several), every one an AlterStmt item;" << kinds);
}

TEST_CASE("sql l2: B5g3, AlterRef reads ALTER TABLE's actions", "[sql][l2]")
{
    auto parsed = parse_sql("ALTER TABLE IF EXISTS ONLY s.t ADD COLUMN IF NOT EXISTS c int DEFAULT 1 CHECK (c > 0), "
                            "ALTER COLUMN d TYPE bigint USING d::bigint, ALTER COLUMN e SET DEFAULT 2, "
                            "ADD CONSTRAINT k UNIQUE (a) INCLUDE (b), ADD CONSTRAINT f FOREIGN KEY (a) REFERENCES p NOT VALID, "
                            "DROP CONSTRAINT g CASCADE, ALTER COLUMN h ADD GENERATED ALWAYS AS IDENTITY (START WITH 5), "
                            "SET (fillfactor = 50);\n"
                            "ALTER TABLE p ATTACH PARTITION q FOR VALUES IN (1, 2);\n"
                            "ALTER TABLE p DETACH PARTITION q CONCURRENTLY;\n"
                            "ALTER MATERIALIZED VIEW m RENAME COLUMN a TO b");
    if (!parsed) FAIL(sql_message(parsed.error()));
    REQUIRE(parsed->size() == 4);
    const auto& head = *(*parsed)[0];
    const auto head_more = statements_of(head);   // B6d
    REQUIRE(head_more.size() == 7);
    const AlterRef add(head);
    CHECK(add.name() == "t");
    CHECK(add.schema() == "s");
    CHECK(add.if_exists());
    CHECK(add.only());
    CHECK(add.alter_op() == "add");
    CHECK(add.column_if());
    REQUIRE(add.columns().size() == 1);
    CHECK(add.columns()[0].default_);
    CHECK(add.checks().size() == 1);
    CHECK(add.alter_text().starts_with("ALTER TABLE s.t ADD COLUMN"));
    const AlterRef ty(*head_more[0]);
    CHECK(ty.alter_op() == "type");
    CHECK(ty.column() == "d");
    CHECK(ty.using_expr());
    CHECK(ty.type_pos() > 0);
    CHECK(ty.column_pos() > 0);
    CHECK(ty.name() == "t");
    const AlterRef df(*head_more[1]);
    CHECK(df.alter_op() == "default");
    CHECK(df.default_());
    const AlterRef uk(*head_more[2]);
    CHECK(uk.alter_op() == "add_constraint");
    CHECK(uk.unique_keys() == std::vector<std::vector<std::string>>{{"a"}});
    CHECK(uk.key_names() == std::vector<std::string>{"k"});
    CHECK(uk.key_includes() == std::vector<std::vector<std::string>>{{"b"}});
    CHECK(uk.constraint_text() == "UNIQUE (a) INCLUDE (b)");
    const AlterRef fk(*head_more[3]);
    REQUIRE(fk.fkeys().size() == 1);
    CHECK(fk.fkeys()[0].table == "p");
    CHECK(fk.fkeys()[0].not_valid);   // (the key's attribute, as the parse reads it)
    const AlterRef dc(*head_more[4]);
    CHECK(dc.alter_op() == "drop_constraint");
    CHECK(dc.column() == "g");
    CHECK(dc.cascade());
    const AlterRef id(*head_more[5]);
    CHECK(id.alter_op() == "identity_add");
    CHECK(id.identity() == 'a');
    CHECK(id.seq().size() == 1);
    const AlterRef ro(*head_more[6]);
    CHECK(ro.alter_op() == "set_reloptions");
    CHECK(ro.reloptions() == std::vector<std::pair<std::string, std::string>>{{"fillfactor", "50"}});

    const AlterRef at(*(*parsed)[1]);
    CHECK(at.alter_op() == "attach");
    CHECK(at.part_child() == "q");
    const auto b = at.part_bound();
    REQUIRE(b);
    CHECK(b->kind == 'l');
    CHECK(b->values.size() == 2);
    const AlterRef de(*(*parsed)[2]);
    CHECK(de.alter_op() == "detach");
    CHECK(de.part_detach() == "concurrently");
    const AlterRef mv(*(*parsed)[3]);
    CHECK(mv.matview());
    CHECK(mv.alter_op() == "rename");
    CHECK(mv.column() == "a");
    CHECK(mv.target() == "b");

    // An action changed by the engine: its fields out, written again.
    ast::Draft u = alter_unsealed(*head_more[2]);
    CHECK(!u.item);
    CHECK(u.key_names == std::vector<std::string>{"k"});
    u.key_names = {"k2"};
    const ast::StmtP sealed = seal_alter(u);
    CHECK(AlterRef(*sealed).key_names() == std::vector<std::string>{"k2"});
    CHECK(AlterRef(*sealed).key_includes() == std::vector<std::vector<std::string>>{{"b"}});
}

// M4 B6c: a statement's query is its item's. Every SELECT of the regression inputs is a
// SelectStmt item; every EXPLAIN / DECLARE of a query, CREATE VIEW and CREATE TABLE ... AS
// (a materialized view's) holds its query in its item; statement_query() reads it as L2.
TEST_CASE("sql l2: B6c, every statement's query its item's", "[sql][l2]")
{
    size_t stmts = 0;
    std::map<int, size_t> kinds;
    std::map<std::string, std::string> broken;
    std::function<void(const ast::Stmt&, const std::string&)> check = [&](const ast::Stmt& s, const std::string& where) {
        for (const auto& m: statements_of(s)) check(*m, where);   // B6d: more, atomic, inner
        const QueryH q = statement_query(s);
        if (s.kind == ast::SK::select) {
            if (!s.item || s.item.m.schema_type_code() != l2::code::SelectStmt) broken.try_emplace("a SELECT not a SelectStmt item", where);
            if (!q) broken.try_emplace("a SELECT without its query", where);
        }
        if ((s.kind == ast::SK::create_view || s.kind == ast::SK::declare_cursor) && !q) broken.try_emplace("no query", where);
        if (!q) return;
        stmts++;
        kinds[int(s.kind)]++;
        if (!q->is_l2() || q.doc() != s.item.doc) broken.try_emplace("not the item's L2 query", where);
    };
    for (const auto& f: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (f.path().extension() != ".sql") continue;
        std::ifstream in(f.path());
        std::stringstream ss;
        ss << in.rdbuf();
        for (const auto& st: sql_corpus::statements(ss.str())) {
            auto parsed = parse_sql(st);
            if (!parsed) continue;
            for (const auto& s: *parsed) {
                if (s) check(*s, f.path().filename().string() + ": " + st);
            }
        }
    }
    std::string bad;
    for (const auto& [why, st]: broken) bad += "\n  " + why + ": " + st.substr(0, 200);
    INFO("broken:" << bad);
    CHECK(broken.empty());
    CHECK(stmts > 8000);
    CHECK(kinds.size() >= 5);   // select, explain, declare, create view, create table
    WARN("sql l2 B6c: " << stmts << " statements' queries of " << kinds.size() << " kinds, every one its item's");
}

TEST_CASE("sql l2: B6c, a statement's query read from its item", "[sql][l2]")
{
    auto parsed = parse_sql("SELECT 1 AS a; EXPLAIN SELECT 2; DECLARE c CURSOR FOR SELECT 3; CREATE VIEW v AS SELECT 4; "
                            "CREATE TABLE t AS SELECT 5; CREATE TABLE u (a int); INSERT INTO u SELECT 6");
    REQUIRE(parsed);
    REQUIRE(parsed->size() == 7);
    const auto item = [&](size_t i) { return statement_query(*(*parsed)[i])->items()[0].expr().text(); };
    CHECK((*parsed)[0]->item.m.schema_type_code() == l2::code::SelectStmt);
    CHECK(statement_query(*(*parsed)[0])->items()[0].alias() == "a");
    for (size_t i = 0; i < 5; i++) CHECK(item(i) == std::to_string(i + 1));
    CHECK(!statement_query(*(*parsed)[5]));   // no query
    CHECK(!statement_query(*(*parsed)[6]));   // an INSERT's source is DmlRef's
    CHECK(DmlRef(*(*parsed)[6]).query());
    // A cursor's query statement: a SELECT with its DECLARE's item (execute.cpp).
    ast::Stmt cs;
    cs.kind = ast::SK::select;
    cs.item = (*parsed)[2]->item;
    CHECK(statement_query(cs)->items()[0].expr().text() == "3");
    // The subquery's column definition list: the parse's syntax error (PB1).
    auto bad = parse_sql("SELECT * FROM (SELECT 1) AS t(a int)");
    REQUIRE_FALSE(bad);
    CHECK(sql_message(bad.error()) == "syntax error at or near \"int\"");
}

// M4 B6d: a statement's statements are its item's (Statement at key 41), read by
// statements_of / inner_of; a statement holds no statements of its own.
template <typename S>
concept HasStatements = requires(const S& s) { s.more; s.inner; s.atomic; };
static_assert(!HasStatements<ast::Stmt>, "a statement's statements are its item's (B6d)");
static_assert(HasStatements<ast::Draft>);

TEST_CASE("sql l2: B6d, a statement's statements read from its item", "[sql][l2]")
{
    static_assert(l2::code::Statement == ir::l3::Statement::idl_code, "statements_of's L2 code is lib/ir/l3.logos's");
    auto parsed = parse_sql("ALTER TABLE t ADD COLUMN a int, DROP COLUMN b;"
                            "CREATE SCHEMA s CREATE TABLE x (a int) CREATE VIEW v AS SELECT 1;"
                            "PREPARE q AS SELECT 2;"
                            "COPY (SELECT 3) TO STDOUT;"
                            "CREATE FUNCTION f() RETURNS int BEGIN ATOMIC SELECT 4; SELECT 5; END;"
                            "ALTER DEFAULT PRIVILEGES GRANT SELECT ON TABLES TO r;"
                            "CREATE TABLE y (a int)");
    if (!parsed) FAIL(sql_message(parsed.error()));
    REQUIRE(parsed->size() == 7);
    const auto& p = *parsed;
    const auto alter = statements_of(*p[0]);
    REQUIRE(alter.size() == 1);
    CHECK(alter[0]->kind == ast::SK::alter_table);
    CHECK(AlterRef(*alter[0]).column() == "b");   // DROP COLUMN b
    CHECK(alter[0]->item.doc == p[0]->item.doc);   // one document
    const auto elems = statements_of(*p[1]);
    REQUIRE(elems.size() == 2);
    CHECK(elems[0]->kind == ast::SK::create_table);
    CHECK(CreateTableRef(*elems[0]).name() == "x");
    CHECK(elems[1]->kind == ast::SK::create_view);
    CHECK(statement_query(*elems[1])->items()[0].expr().text() == "1");
    const auto prep = inner_of(*p[2]);
    REQUIRE(prep);
    CHECK(prep->kind == ast::SK::select);
    CHECK(statement_query(*prep)->items()[0].expr().text() == "2");
    const auto copy = inner_of(*p[3]);
    REQUIRE(copy);
    CHECK(statement_query(*copy)->items()[0].expr().text() == "3");
    const auto fn = RoutineRef(*p[4]).fn();
    REQUIRE(fn.atomic.size() == 2);
    CHECK(statement_query(*fn.atomic[1])->items()[0].expr().text() == "5");
    const auto dp = inner_of(*p[5]);
    REQUIRE(dp);
    CHECK(GrantRef(*dp).object_kind() == "tables");
    CHECK(statements_of(*p[6]).empty());
    CHECK(!inner_of(*p[6]));
}
