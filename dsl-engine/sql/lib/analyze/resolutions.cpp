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

    void order(const std::vector<OrderItem>& items)
    {
        for (const auto& o: items) expr(o.expr.get());
    }

    void window(const WindowDef* w)
    {
        if (!w) return;
        for (const auto& p: w->partition) expr(p.get());
        order(w->order);
        expr(w->start.n.get());
        expr(w->end.n.get());
    }

    void expr(const Expr* e)
    {
        if (!e || !missing.empty()) return;
        if (e->kind == EK::column) {
            const auto it = rec.nodes.find(e);
            if (it == rec.nodes.end() || !placed(it->second)) {
                miss(std::format("column {}{}{}{}", e->qual, e->qual.empty() ? "" : ".", e->star ? "*" : e->text,
                                 it == rec.nodes.end() ? "" : " (its level or range)"), e->pos);
            }
        }
        if (e->kind == EK::func && !e->over && !e->star && !e->filter && e->agg_order.empty() && !rec.nodes.contains(e) && user_fn(e->op)) {
            miss(std::format("function {}", e->op), e->pos);
        }
        for (const auto& a: e->args) expr(a.get());
        expr(e->else_.get());
        expr(e->filter.get());
        order(e->agg_order);
        window(e->over.get());
        query(e->query.get());
    }

    void table(const TableRef* t)
    {
        if (!t || !missing.empty()) return;
        switch (t->kind) {
            case TableRef::K::table:
                if (!rec.nodes.contains(t)) miss(std::format("relation {}{}{}", t->schema, t->schema.empty() ? "" : ".", t->name), t->pos);
                break;
            case TableRef::K::subquery: query(t->query.get()); break;
            case TableRef::K::join:
                table(t->left.get());
                table(t->right.get());
                expr(t->on.get());
                break;
            case TableRef::K::function:
                if (!t->jtable && !rec.nodes.contains(t) && user_fn(t->schema.empty() || t->schema == "pg_catalog" ? t->name : t->schema + "." + t->name)) {
                    miss(std::format("function {}", t->name), t->pos);
                }
                for (const auto& a: t->args) expr(a.get());
                if (t->jtable) {
                    expr(t->jtable->context.get());
                    for (const auto& p: t->jtable->passing) expr(p.get());
                }
                break;
        }
    }

    void query(const Query* q)
    {
        if (!q || !missing.empty()) return;
        for (const auto& c: q->with) query(c.query.get());
        query(q->left.get());
        query(q->right.get());
        for (const auto& row: q->values) {
            for (const auto& v: row) expr(v.get());
        }
        for (const auto& d: q->distinct_on) expr(d.get());
        for (const auto& t: q->from) table(t.get());
        for (const auto& i: q->items) {
            if (i.star) {
                const auto it = rec.stars.find(&i);
                if (it == rec.stars.end() || !std::ranges::all_of(it->second, placed)) {
                    miss(std::format("{}{}*", i.star_qual, i.star_qual.empty() ? "" : "."), i.pos);
                }
                continue;
            }
            expr(i.expr.get());
        }
        expr(q->where.get());
        for (const auto& g: q->group) expr(g.get());
        expr(q->having.get());
        for (const auto& [name, w]: q->windows) window(w.get());
        order(q->order);
        expr(q->limit.get());
        expr(q->offset.get());
    }
};

}   // namespace

std::string resolutions_missing(const Query& q, const Binder::Resolutions& rec, const std::function<bool(const std::string&)>& user_fn)
{
    LawWalk w{rec, user_fn, {}};
    w.query(&q);
    return w.missing;
}

}   // namespace memoria::sql
