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
            case TableRef::K::program:
                t = rec.program(t);
                if (std::string_view(t.program_kinds()).empty()) miss("a Datalog program", t.pos());
                for (const auto& in: t.program_inputs()) query(in.query);
                break;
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

    // S9c: a query that writes.
    void assigns(Assigns xs)
    {
        for (const AssignRef a: xs) {
            expr(a.value());
            for (ExprRef x: a.subs()) expr(x);
        }
    }
    void modify(ModifyRef m)
    {
        if (!m) return;
        assigns(m.sets());
        query(m.source());
        for (ExprRef k: m.keys()) expr(k);
        expr(m.keys_cond());
        assigns(m.conflict_sets());
        expr(m.conflict_cond());
        for (const ModifyWhenRef w: m.whens()) {
            expr(w.cond());
            assigns(w.sets());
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
        modify(q.modify());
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

std::string l4_text(const RExpr& r) { return r ? r.doc()->text(r) : std::string(); }
std::string l4_text(const SExpr& e) { return e ? e.doc()->text(e) : std::string(); }

std::string relations_whole(const std::string& l4, const Catalog& c, const std::vector<uint64_t>& path)
{
    static const std::string call = std::format("fn{}('", int(Fn::reg_in));
    std::string r;
    size_t at = 0;
    while (true) {
        const size_t i = l4.find(call, at);
        if (i == std::string::npos) return r + l4.substr(at);
        const size_t from = i + call.size(), end = l4.find("'::text", from);   // (a quote in it is as it is)
        if (end == std::string::npos) return r + l4.substr(at);
        r += l4.substr(at, from - at) + l3::relation_whole_name(c, std::string_view(l4).substr(from, end - from), &path);
        at = end;
    }
}

Expected<void> Binder::query_round_trip(QueryRef q, const Resolutions& rec, const RExpr& r)
{
    l3::Scope sc;
    sc.cat = &st_.catalog().cat();
    sc.rec = &rec;
    const auto path = st_.catalog().search_schema_oids();
    sc.path = &path;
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
    // (A document of its own, though this binder's is in scope.)
    const BindScope apart(nullptr);
    auto r2 = [&] {
        const auto in = b.doc_.scope(st_);
        return b.query(**back, nullptr, nullptr);
    }();
    if (!r2) return sql_error("XX000", std::format("M3 Q2: the query's tree read back does not bind: {}", sql_message(r2.error())));
    const std::string a = relations_whole(l4_text(r), *sc.cat, path), c = relations_whole(l4_text(*r2), *sc.cat, path);
    if (a != c) {
        size_t i = 0;
        while (i < a.size() && i < c.size() && a[i] == c[i]) i++;
        const size_t from = i > 80 ? i - 80 : 0;
        return sql_error("XX000", std::format("M3 Q2: the query's tree read back binds to other L4, at {}: {} | {}", i, a.substr(from, 160),
                                              c.substr(from, 160)));
    }
    if (q.is_return()) {   // no statement by itself
        round_trips++;
        return {};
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
    if (!stmts || stmts->size() != 1) {
        return sql_error("XX000", std::format("M3 Q2b: the query's text does not parse: {}: {}", *text,
                                              stmts ? std::string("not one query") : sql_message(stmts.error())));
    }
    auto parsed = stored_query(st_, *(*stmts)[0]);   // S9c: a statement that writes too
    if (!parsed || !*parsed) {
        return sql_error("XX000", std::format("M3 Q2b: the query's text is no query: {}: {}", *text,
                                              parsed ? std::string("a statement of another kind") : sql_message(parsed.error())));
    }
    std::vector<SqlType> params3 = params_;
    Binder b3(st_, pool_, params3);
    b3.check_populated = check_populated;
    b3.rls_off = rls_off;
    b3.temp_function = temp_function;
    b3.collect_relations = collect_relations;
    Resolutions rec3;
    b3.resolutions = &rec3;
    const QueryRef q3 = **parsed;
    auto p3 = [&] {
        const auto in = b3.doc_.scope(st_);
        return b3.query(q3, nullptr, nullptr);
    }();
    if (!p3) return sql_error("XX000", std::format("M3 Q2b: the query's text does not bind: {}: {}", *text, sql_message(p3.error())));
    l3::Scope sc3;
    sc3.cat = sc.cat;
    sc3.rec = &rec3;
    sc3.path = &path;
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
