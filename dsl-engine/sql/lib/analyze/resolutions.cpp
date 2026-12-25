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

// M3 Q1 (docs/sql-stored-queries-design.md, Q-D1): the binder's record of what it
// resolved, and its law: each name of a query the binder resolved is in the record.

#include "internal.hpp"
#include "l3.hpp"

#include <memoria/sql/errors.hpp>
#include <memoria/sql/parser.hpp>
#include <logos/writ/semantics.hpp>
#include <logos/writ/stringify.hpp>

#include <format>

namespace memoria::sql {

using namespace ast;

namespace {

// The first name of a query not in the record: "" when every one is.
struct LawWalk {
    const Binder::Resolutions& rec;
    const std::function<bool(const std::string&)>& user_fn;
    std::string missing;

    void miss(std::string what, Pos pos)
    {
        if (missing.empty()) missing = std::format("{} at {}", what, pos);
    }

    // A column's level and range, an output column's level: each one's.
    static bool placed(const Binder::Resolution& r)
    {
        using K = Binder::Resolution::K;
        if (r.kind == K::column) return r.level && r.range;
        if (r.kind == K::output) return r.level != nullptr;
        return true;
    }

    void order(Sorts items)
    {
        for (const SortRef o: items) expr(o.expr());
    }

    void window(WindowRef w)
    {
        if (!w) return;
        for (ExprRef p: w.partition()) expr(p);
        order(w.order());
        expr(w.start().n);
        expr(w.end().n);
    }

    void expr(ExprRef e)
    {
        if (!e || !missing.empty()) return;
        if (e.kind() == EK::column) {
            const auto it = rec.nodes.find(e.id());
            if (it == rec.nodes.end() || !placed(it->second)) {
                miss(std::format("column {}{}{}{}", e.qual(), e.qual().empty() ? "" : ".", e.star() ? std::string_view("*") : e.text(),
                                 it == rec.nodes.end() ? "" : " (its level or range)"), e.pos());
            }
        }
        if (e.kind() == EK::func && !e.over() && !e.star() && !e.filter() && e.agg_order().empty() && !rec.nodes.contains(e.id()) && user_fn(e.op())) {
            miss(std::format("function {}", e.op()), e.pos());
        }
        for (ExprRef a: e.args()) expr(a);
        expr(e.else_());
        expr(e.filter());
        order(e.agg_order());
        window(e.over());
        query(e.query());
    }

    void table(RangeRef t)
    {
        if (!t || !missing.empty()) return;
        switch (t.kind()) {
            case TableRef::K::table:
                if (!rec.nodes.contains(t.id())) miss(std::format("relation {}{}{}", t.schema(), t.schema().empty() ? "" : ".", t.name()), t.pos());
                break;
            case TableRef::K::subquery: query(t.query()); break;
            case TableRef::K::join:
                table(t.left());
                table(t.right());
                expr(t.on());
                break;
            case TableRef::K::function:
                if (!t.has_jtable() && !rec.nodes.contains(t.id())
                    && user_fn(t.schema().empty() || t.schema() == "pg_catalog" ? std::string(t.name()) : std::format("{}.{}", t.schema(), t.name()))) {
                    miss(std::format("function {}", t.name()), t.pos());
                }
                for (ExprRef a: t.args()) expr(a);
                if (const auto jt = t.jtable()) {
                    expr(jt->context);
                    for (const auto& p: jt->passing) expr(p);
                }
                break;
        }
    }

    void query(QueryRef q)
    {
        if (!q || !missing.empty()) return;
        for (const CteRef c: q.with()) query(c.query());
        query(q.left());
        query(q.right());
        for (const auto row: q.values()) {
            for (ExprRef v: row) expr(v);
        }
        for (ExprRef d: q.distinct_on()) expr(d);
        for (const RangeRef t: q.from()) table(t);
        for (const ItemRef i: q.items()) {
            if (i.expr() && i.expr().kind() == EK::field && i.expr().star()) {   // (x).*: its fields
                if (!rec.stars.contains(i.id())) miss("(x).*", i.pos());
                expr(i.expr().args().empty() ? ExprRef() : i.expr().args()[0]);
                continue;
            }
            if (i.star()) {
                const auto it = rec.stars.find(i.id());
                if (it == rec.stars.end() || !std::ranges::all_of(it->second, placed)) {
                    miss(std::format("{}{}*", i.star_qual(), i.star_qual().empty() ? "" : "."), i.pos());
                }
                continue;
            }
            expr(i.expr());
        }
        expr(q.where());
        for (ExprRef g: q.group()) expr(g);
        expr(q.having());
        for (const WindowRef w: q.windows()) window(w);
        order(q.order());
        expr(q.limit());
        expr(q.offset());
    }
};

}   // namespace

std::string resolutions_missing(QueryRef q, const Binder::Resolutions& rec, const std::function<bool(const std::string&)>& user_fn)
{
    LawWalk w{rec, user_fn, {}};
    w.query(q);
    return w.missing;
}

}   // namespace memoria::sql

namespace memoria::sql {

namespace {

void fp_plan(const Plan* p, std::string& out);

void fp_type(const SqlType& t, std::string& out)
{
    out += std::format("{}.{}.{}.{};", int(t.id), int(t.elem), t.mod, t.coll);
}

void fp_expr(const BExpr* e, std::string& out)
{
    if (!e) {
        out += "_";
        return;
    }
    out += std::format("(k{} f{} d{} i{} n{} g{} c{}.{} ", int(e->get_kind()), int(e->get_fn()), int(e->get_dl()), e->get_index(), int(e->get_negated()), int(e->get_flag()),
                       int(e->get_coll_how()), e->get_coll());
    fp_type(e->get_type(), out);
    if (e->get_kind() == BK::constant) {
        auto t = format(e->get_val());
        out += t ? "'" + *t + "'" : std::string("null");
    }
    if (e->get_ufn()) out += std::format(" u{}", e->get_ufn()->oid);
    if (e->get_jspec()) out += " j" + e->get_jspec()->key;
    for (const auto& a: e->get_args()) fp_expr(a.get(), out);
    if (e->get_else()) {
        out += " e";
        fp_expr(e->get_else().get(), out);
    }
    if (e->get_lhs()) {
        out += " l";
        fp_expr(e->get_lhs().get(), out);
    }
    for (const auto& a: e->get_items()) {
        out += " i";
        fp_expr(a.get(), out);
    }
    if (e->get_sub()) {
        out += " s";
        fp_plan(e->get_sub().get(), out);
    }
    out += ")";
}

void fp_exprs(const std::vector<BExprP>& xs, std::string& out)
{
    out += "[";
    for (const auto& x: xs) fp_expr(x.get(), out);
    out += "]";
}

void fp_agg(const AggSpec& a, std::string& out)
{
    out += std::format("{{a{} d{} j{} ", int(a.fn), int(a.distinct), int(a.json_flags));
    fp_type(a.type, out);
    fp_expr(a.arg.get(), out);
    fp_expr(a.arg2.get(), out);
    fp_exprs(a.order, out);
    for (bool b: a.desc) out += b ? "D" : "A";
    for (bool b: a.nulls_first) out += b ? "F" : "L";
    fp_expr(a.filter.get(), out);
    fp_exprs(a.witnesses, out);
    out += "}";
}

void fp_plan(const Plan* p, std::string& out)
{
    if (!p) {
        out += "~";
        return;
    }
    out += std::format("[P{} j{} s{} a{} nd{} c{} wt{} t{} ", int(p->kind), int(p->join), int(p->setop), int(p->all), p->ndistinct, p->cte,
                       int(p->with_ties), p->table ? p->table->oid : 0);
    for (const auto& t: p->types) fp_type(t, out);
    for (const auto& n: p->names) out += n + ",";
    for (bool b: p->desc) out += b ? "D" : "A";
    for (bool b: p->nulls_first) out += b ? "F" : "L";
    fp_expr(p->pred.get(), out);
    fp_exprs(p->exprs, out);
    fp_exprs(p->exprs2, out);
    for (const auto& r: p->rows) fp_exprs(r, out);
    fp_expr(p->limit.get(), out);
    fp_expr(p->offset.get(), out);
    fp_expr(p->lo.get(), out);
    fp_expr(p->hi.get(), out);
    fp_exprs(p->in_items, out);
    for (const auto& a: p->aggs) fp_agg(a, out);
    for (const auto& w: p->wins) {
        out += std::format("{{w{} m{} x{} {}.{} ", int(w.fn), int(w.mode), int(w.exclude), int(w.start.kind), int(w.end.kind));
        fp_exprs(w.args, out);
        fp_agg(w.agg, out);
        fp_exprs(w.partition, out);
        fp_exprs(w.order, out);
        for (bool b: w.desc) out += b ? "D" : "A";
        fp_expr(w.start.n.get(), out);
        fp_expr(w.end.n.get(), out);
        out += "}";
    }
    for (const auto& s: p->srfs) {
        out += std::format("{{r{} t{} c{} u{} ", int(s.kind), int(s.tsrf), s.col, s.ufn ? s.ufn->oid : 0);
        fp_exprs(s.args, out);
        out += "}";
    }
    fp_plan(p->in.get(), out);
    fp_plan(p->in2.get(), out);
    out += "]";
}

}   // namespace

std::string expr_fingerprint(const BExpr& e)
{
    std::string r;
    fp_expr(&e, r);
    return r;
}

std::string plan_fingerprint(const Plan& p)
{
    std::string r;
    for (const auto& l: explain(p)) r += l + "\n";
    fp_plan(&p, r);
    return r;
}

Expected<void> Binder::query_round_trip(QueryRef q, const Resolutions& rec, const Plan& p)
{
    l3::Scope sc;
    sc.cat = &st_.catalog().cat();
    sc.rec = &rec;
    // A statement's WITH (an INSERT's, a data-modifying one's) and a PL/pgSQL statement's
    // variables are no stored query's.
    if (!cte_env_.empty() || (st_.catalog().param_scope && !st_.catalog().param_scope->vars.empty())) {
        if (round_trip_skipped) round_trip_skipped(!cte_env_.empty() ? "a statement's WITH" : "a PL/pgSQL statement");
        return {};
    }
    auto doc = l3::query_of(q, sc);
    if (!doc) {
        if (sqlstate(doc.error()) == "0A000") {
            if (round_trip_skipped) round_trip_skipped(sql_message(doc.error()));
            return {};
        }
        return sql_error("XX000", std::format("M3 Q2: the query's tree: {}", sql_message(doc.error())));
    }
    auto back = l3::query_l2(*doc, sc);   // B6e2
    if (!back) return sql_error("XX000", std::format("M3 Q2: the query's tree read back: {}", sql_message(back.error())));
    std::vector<SqlType> params = params_;
    Binder b(st_, pool_, params);
    b.check_populated = check_populated;
    b.rls_off = rls_off;
    b.temp_function = temp_function;
    b.collect_relations = collect_relations;
    Resolutions none;
    b.resolutions = &none;
    auto p2 = [&]() -> Expected<PlanP> {
        const auto in = b.doc_.scope(st_);
        LOGOS_TRY(auto r, b.query(**back, nullptr, nullptr));
        return compile(std::move(r));
    }();
    if (!p2) return sql_error("XX000", std::format("M3 Q2: the query's tree read back does not bind: {}", sql_message(p2.error())));
    const std::string a = plan_fingerprint(p), c = plan_fingerprint(**p2);
    if (a != c) {
        size_t i = 0;
        while (i < a.size() && i < c.size() && a[i] == c[i]) i++;
        const size_t from = i > 80 ? i - 80 : 0;
        return sql_error("XX000", std::format("M3 Q2: the query's tree read back binds to another plan, at {}: {} | {}", i, a.substr(from, 160),
                                              c.substr(from, 160)));
    }
    // Q-L3: printed, parsed, bound with a record and written, the same tree.
    auto text = query_sql(**back);
    if (!text) {
        if (sqlstate(text.error()) == "0A000") {
            if (round_trip_skipped) round_trip_skipped(sql_message(text.error()));
            round_trips++;
            return {};
        }
        return sql_error("XX000", std::format("M3 Q2b: the query's text: {}", sql_message(text.error())));
    }
    auto stmts = parse_sql(*text);
    if (!stmts || stmts->size() != 1 || !statement_query(*(*stmts)[0])) {
        return sql_error("XX000", std::format("M3 Q2b: the query's text does not parse: {}: {}", *text,
                                              stmts ? std::string("not one query") : sql_message(stmts.error())));
    }
    std::vector<SqlType> params3 = params_;
    Binder b3(st_, pool_, params3);
    b3.check_populated = check_populated;
    b3.rls_off = rls_off;
    b3.temp_function = temp_function;
    b3.collect_relations = collect_relations;
    Resolutions rec3;
    b3.resolutions = &rec3;
    const QueryRef q3 = *statement_query(*(*stmts)[0]);
    auto p3 = b3.query(q3, nullptr, nullptr);
    if (!p3) return sql_error("XX000", std::format("M3 Q2b: the query's text does not bind: {}: {}", *text, sql_message(p3.error())));
    l3::Scope sc3;
    sc3.cat = sc.cat;
    sc3.rec = &rec3;
    auto doc3 = l3::query_of(q3, sc3);
    if (!doc3) return sql_error("XX000", std::format("M3 Q2b: the query's text's tree: {}: {}", *text, sql_message(doc3.error())));
    if (!logos::writ::writ_equal(doc->root(), doc3->root())) {
        const std::string a = logos::writ::stringify(*doc), c = logos::writ::stringify(*doc3);
        size_t i = 0;
        while (i < a.size() && i < c.size() && a[i] == c[i]) i++;
        const size_t from = i > 100 ? i - 100 : 0;
        return sql_error("XX000", std::format("M3 Q2b: the query's text makes another tree: {} -- at {}: {} | {}", *text, i, a.substr(from, 200),
                                              c.substr(from, 200)));
    }
    round_trips++;
    return {};
}

}   // namespace memoria::sql
